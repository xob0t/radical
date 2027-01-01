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

#include <lz4.h>

#include "assets/assets.h"
#include "core/sha256.h"
#include "gfx/device.h"
#include "gfx/gxm/gxm_image.h"
#include "player/player.h"
#include "render/formats.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/texture_pack_file.h"
#include "render/texture_subst.h"
#include "render/texture_subst_manifest.h"
#include "serialize/asset_db.h"
#include "serialize/io.h"
#include "serialize/prefetch.h"
#include "test_assert.h"
#include "test_env.h"
#include "test_runner.h"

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

// Only the file identity and name are needed. Use a format 17 file with empty metadata tables.
std::unique_ptr<serialize::SerializedFile> source_file() {
    std::vector<uint8_t> bytes(64);
    bytes[3] = 44;   // metadata size, excluding the 20-byte header
    bytes[7] = 64;   // file size
    bytes[11] = 17;  // format
    bytes[15] = 64;  // data offset
    return serialize::SerializedFile::open(std::make_unique<serialize::MemoryFile>(std::move(bytes)),
                                           "sharedassets0.assets", nullptr);
}

void test_header_reuse(const fs::path& data) {
    using namespace texture_subst;
    auto file = source_file();
    auto other = source_file();
    expect(file && other, "source files open");
    if (!file || !other) return;
    Texture2D tex;
    tex.source = {file.get(), 1};
    tex.name = "a";
    tex.width = 4;
    tex.height = 2;
    tex.mip_count = 1;
    tex.readable = false;
    auto header = asset(1, "a");
    auto check = [&] { remember_bound_header(tex, header); };
    auto miss = [&] { return load_bound_header(tex) == Load::NotListed; };
    // Bound packs enable validated header reuse by default.
    check();
    expect(load_bound_header(tex) == Load::Loaded && tex.pixels == std::vector<uint8_t>(16, 0x40),
           "bound header reuse defaults on");
    tex.pixels.clear();
    tex.source_loaded = false;
    // RADICAL_TEXTURE_SUBST_REUSE_HEADER=0 opts out for bound packs.
    radical::test::set_env("RADICAL_TEXTURE_SUBST_REUSE_HEADER", "0");
    expect(open_for_data(data.generic_string(), ""), "reopen bound pack with REUSE_HEADER=0");
    check();
    expect(miss(), "RADICAL_TEXTURE_SUBST_REUSE_HEADER=0 disables bound header reuse");
    // Unbound packs never reuse headers (even with default unset or explicit =1).
    radical::test::set_env("RADICAL_TEXTURE_SUBST_REUSE_HEADER", "");
    const auto manifest = data / "radical-textures" / "manifest.bin";
    expect(open_for_data(data.parent_path().generic_string(), manifest.generic_string()), "unbound explicit pack opens");
    check();
    expect(miss(), "unbound pack must still check the source bytes by default");
    radical::test::set_env("RADICAL_TEXTURE_SUBST_REUSE_HEADER", "1");
    expect(open_for_data(data.parent_path().generic_string(), manifest.generic_string()), "unbound explicit pack opens with =1");
    check();
    expect(miss(), "unbound pack must still check the source bytes even with REUSE_HEADER=1");
    radical::test::set_env("RADICAL_TEXTURE_SUBST_REUSE_HEADER", "");
    radical::test::set_env("RADICAL_TEXTURE_SUBST_VERIFY", "1");
    expect(open_for_data(data.generic_string(), ""), "bound pack defaults header reuse on with stored verification");
    check();
    header.stream_data.offset++;
    check();
    expect(miss(), "a stale stream range invalidates an earlier match");
    header.stream_data.offset--;
    header.is_readable = true;
    check();
    expect(miss(), "readable textures require normal validation");
    header.is_readable = false;
    check();
    tex.source.file = other.get();
    expect(miss(), "different source file with the same name");
    tex.source.file = file.get();
    tex.source.path_id = 2;
    expect(miss(), "different source path ID");
    tex.source.path_id = 1;
    tex.width++;
    expect(miss(), "changed logical dimensions");
    tex.width--;
    tex.source_loaded = true;
    expect(miss(), "already loaded");
    tex.source_loaded = false;
    expect(container_reads_for_test() == 0, "no speculative reads on header checks");
    const long index = find_listed(file->name(), 1, nullptr);
    expect(index >= 0 && prefetch_stored(index, serialize::prefetch::generation().load()), "prefetch matching entry");
    expect(load_bound_header(tex) == Load::Loaded && tex.pixels == std::vector<uint8_t>(16, 0x40) &&
               tex.stored_width == 2 && tex.width == 4 && prefetched_bytes() == 0,
           "cached header consumes the exact prefetched texels");
    expect(container_reads_for_test() == 1 && stored_hashes_for_test() == 1, "prefetch verifies once");
    expect(open_for_data(data.generic_string(), "") && miss(), "same manifest reopened invalidates prior headers");
    check();
    expect(load_bound_header(tex) == Load::Loaded && stored_hashes_for_test() == 1,
           "cached header still verifies a direct stored read");
    log_run_end();
    tex.revoke_prewarm_eviction();
    expect(!tex.source && !tex.bound_header.generation && miss(), "content mutation drops the source and header");
    radical::test::set_env("RADICAL_TEXTURE_SUBST_REUSE_HEADER", "");
    radical::test::set_env("RADICAL_TEXTURE_SUBST_VERIFY", "");
}

// Minimal mock gfx::Device to verify GXM-like passthrough vs D3D11-like CPU expansion on P4/P8.
class MockPalettedDevice final : public gfx::Device {
public:
    bool support_paletted = false;
    std::vector<gfx::TextureDesc> created;
    std::vector<std::vector<uint8_t>> uploaded;

    bool texture_supported(const gfx::TextureDesc& d) const override {
        if (gfx::is_paletted(d.format)) return support_paletted && !d.render_target && d.mips == 1;
        return d.format != gfx::Format::Unknown;
    }
    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& desc, const void* data, size_t) override {
        if (!texture_supported(desc)) return nullptr;
        created.push_back(desc);
        auto t = std::make_unique<gfx::Texture>();
        t->desc = desc;
        if (data) update_texture(t.get(), 0, data, 0);
        return t;
    }
    void update_texture(gfx::Texture* t, int mip, const void* data, size_t) override {
        if (!t || !data || mip != 0) return;
        const size_t n = gfx::image_size(t->desc.format, t->desc.width, t->desc.height);
        const auto* p = static_cast<const uint8_t*>(data);
        uploaded.emplace_back(p, p + n);
    }
    void generate_mips(gfx::Texture*) override {}
    std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind, size_t, const void*, gfx::BufferUsage) override {
        return nullptr;
    }
    bool update_buffer(gfx::Buffer*, const void*, size_t) override { return false; }
    bool write_buffer(gfx::Buffer*, size_t, const void*, size_t) override { return false; }
    uint64_t insert_fence() override { return 1; }
    bool fence_done(uint64_t) override { return true; }
    std::unique_ptr<gfx::Program> create_program(gfx::Stage, const void*, size_t, const gfx::ProgramLayout*) override {
        return nullptr;
    }
    void set_render_target(gfx::Texture*, gfx::Texture*) override {}
    void target_size(int& w, int& h) const override { w = 64; h = 64; }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void set_constants(gfx::Stage, int, const void*, size_t) override {}
    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void draw(const gfx::DrawCall&) override {}
    void backbuffer_size(int& w, int& h) const override { w = 64; h = 64; }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
};

// Builds a deterministic P4 or P8 payload and its ground-truth RGBA8 pixels for w x h.
void make_paletted_case(gfx::Format fmt, int w, int h, std::vector<uint8_t>& payload, std::vector<uint8_t>& want_rgba) {
    const int ncolors = fmt == gfx::Format::P4 ? 16 : 256;
    const size_t pal_bytes = size_t(ncolors) * 4;
    const size_t row_bytes = gfx::row_pitch(fmt, w);
    payload.assign(pal_bytes + row_bytes * size_t(h), 0);
    for (int i = 0; i < ncolors; i++) {
        payload[size_t(i) * 4 + 0] = uint8_t((i * 37 + 11) & 0xFF);
        payload[size_t(i) * 4 + 1] = uint8_t((i * 73 + 29) & 0xFF);
        payload[size_t(i) * 4 + 2] = uint8_t((i * 151 + 53) & 0xFF);
        payload[size_t(i) * 4 + 3] = uint8_t(i == 0 ? 0 : ((i * 19 + 127) & 0xFF));
    }
    want_rgba.resize(size_t(w) * size_t(h) * 4);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            const uint8_t idx = uint8_t((x * 3 + y * 5 + (x & 1) * 7) % ncolors);
            std::memcpy(&want_rgba[(size_t(y) * size_t(w) + size_t(x)) * 4], &payload[size_t(idx) * 4], 4);
            if (fmt == gfx::Format::P8) {
                payload[pal_bytes + size_t(y) * row_bytes + size_t(x)] = idx;
            } else {
                uint8_t& b = payload[pal_bytes + size_t(y) * row_bytes + size_t(x >> 1)];
                if (x & 1) b |= uint8_t(idx << 4);
                else b |= uint8_t(idx & 0x0Fu);
            }
        }
    }
}

// Writes a v3 substitution pack with one P4_ABGR (15x7) and one P8_ABGR (17x9) texture.
std::string write_paletted_pack(const fs::path& dir, const std::vector<uint8_t>& p4_payload,
                                const std::vector<uint8_t>& p8_payload) {
    fs::create_directories(dir);
    std::vector<uint8_t> container;
    container.insert(container.end(), p4_payload.begin(), p4_payload.end());
    container.insert(container.end(), p8_payload.begin(), p8_payload.end());
    uint8_t own[32];
    sha256(kOwn.data(), kOwn.size(), own);
    struct T {
        int64_t id;
        const char* name;
        uint8_t fmt;
        uint16_t sw, sh;
        uint64_t off, size;
    };
    const T ts[] = {
        {10, "p4_odd", texture_subst::kP4_ABGR, 15, 7, 0, p4_payload.size()},
        {11, "p8_odd", texture_subst::kP8_ABGR, 17, 9, p4_payload.size(), p8_payload.size()},
    };
    W w;
    w.raw(reinterpret_cast<const uint8_t*>("RTXS"), 4);
    w.le(1, 4);
    w.le(0, 4);
    w.str("paletted build");
    w.le(1, 4);
    w.le(2, 4);
    w.le(2, 4);
    w.str("textures.bin");
    w.le(container.size(), 8);
    w.str("sharedassets0.assets");
    w.str("sharedassets0.assets.resS");
    for (const T& t : ts) {
        w.le(0, 4);
        w.le(uint64_t(t.id), 8);
        w.str(t.name);
        w.le(t.sw, 4);
        w.le(t.sh, 4);
        w.le(4, 4);
        w.le(1, 4);
        w.le(uint32_t(t.sw) * t.sh * 4, 4);
        w.le(texture_subst::kStream, 1);
        w.le(0, 1);
        w.le(0, 2);
        w.le(1, 4);
        w.le(uint64_t(t.id) * 100, 8);
        w.le(kOwn.size(), 8);
        w.raw(own, 32);
        w.le(t.fmt, 1);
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
    std::ofstream(dir / "textures.bin", std::ios::binary)
        .write(reinterpret_cast<const char*>(container.data()), std::streamsize(container.size()));
    std::ofstream(dir / "manifest.bin", std::ios::binary)
        .write(reinterpret_cast<const char*>(w.b.data()), std::streamsize(w.b.size()));
    uint8_t d[32];
    sha256(w.b.data(), w.b.size(), d);
    return hex(d, 32);
}

}  // namespace

RADICAL_TEST_MAIN() {
    radical::test::TempDir tmp("radical-texture-subst-test-");
    const fs::path root = tmp.path();
    const fs::path data = root / "Game_Data";
    fs::create_directories(data);
    using texture_subst::Load;

    // No pack, no marker: nothing to open.
    radical::test::set_env("RADICAL_TEXTURE_SUBST_REUSE_HEADER", "");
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
        expect(load(1, asset(1, "a"), {9, 9, 9}) == Load::Mismatch,
               "unbound + VERIFY=0 still rejects mismatched own texels");
        radical::test::set_env("RADICAL_TEXTURE_SUBST_VERIFY", "");
        expect(texture_subst::open_for_data(data.generic_string(), ""), "unbound pack reopens with default verify");
    }
    expect(load(1, asset(1, "a"), {9, 9, 9}) == Load::Mismatch,
           "unbound: an asset whose texels changed (same name, size, format and range) is refused");
    expect(load(1, asset(1, "a"), {}) == Load::Mismatch, "unbound: own texels that can't be read are refused");
    expect(load(2, asset(2, kLongName), kOwn) == Load::Loaded, "a 339-byte name is stored and matched whole");
    expect(load(2, asset(2, kLongName.substr(0, 255)), kOwn) == Load::Mismatch, "a name cut to 255 bytes doesn't match");
    auto readable = asset(1, "a");
    readable.is_readable = true;
    expect(load(1, readable, kOwn) == Load::Refused, "a readable asset the port didn't approve is never substituted");
    expect(!texture_subst::approved_readable("sharedassets0.assets", 1, readable), "and isn't approved");
    bool readable_after = true;
    expect(load(4, inline_asset(kOwn.size()), kOwn, nullptr, nullptr, &readable_after) == Load::Loaded &&
               texture_subst::approved_readable("sharedassets0.assets", 4, inline_asset(kOwn.size())) && !readable_after,
           "a readable asset the port approved is substituted, and only then made not readable");
    readable_after = false;
    expect(load(4, inline_asset(kOwn.size()), {9, 9, 9}, nullptr, nullptr, &readable_after) == Load::Mismatch &&
               readable_after,
           "an approved readable asset whose substitution is refused (its texels' SHA-256) stays readable");
    expect(load(4, inline_asset(kOwn.size(), false), kOwn) == Load::Mismatch &&
               !texture_subst::approved_readable("sharedassets0.assets", 4, inline_asset(kOwn.size(), false)),
           "an approved entry whose asset isn't readable is another build's asset");
    expect(load(4, inline_asset(0), kOwn) == Load::Mismatch, "unbound: inline texels cut to 0 bytes are refused");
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

    test_header_reuse(data);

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
    expect(load(4, inline_asset(3), {}) == Load::Mismatch, "bound: inline texels of another size are refused");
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

    // Paletted P4_ABGR and P8_ABGR round-trip decode on odd/NPOT/POT dimensions + truncation/bounds rejection.
    {
        const int dims[][2] = {{1, 1}, {3, 5}, {15, 7}, {16, 16}, {17, 9}, {256, 256}};
        for (const auto& dim : dims) {
            for (gfx::Format fmt : {gfx::Format::P4, gfx::Format::P8}) {
                std::vector<uint8_t> payload, want, got;
                make_paletted_case(fmt, dim[0], dim[1], payload, want);
                expect(payload.size() == gfx::image_size(fmt, dim[0], dim[1]), "paletted payload size matches gfx::image_size");
                expect(texture_subst::expand_paletted_to_rgba8(fmt, dim[0], dim[1], payload.data(), payload.size(), got) &&
                           got == want,
                       "paletted expand_paletted_to_rgba8 exact RGBA8 match");
                // Truncated payloads (including short palette and 1-byte short indices) must fail cleanly.
                expect(!texture_subst::expand_paletted_to_rgba8(fmt, dim[0], dim[1], payload.data(), payload.size() - 1, got),
                       "paletted expand rejects 1-byte truncation");
                expect(!texture_subst::expand_paletted_to_rgba8(fmt, dim[0], dim[1], payload.data(),
                                                                gfx::palette_bytes(fmt) - 1, got),
                       "paletted expand rejects truncated palette");
            }
        }
        // Explicit P4 nibble order check: low nibble (bits 3..0) = even x, high nibble (bits 7..4) = odd x.
        std::vector<uint8_t> nib(64 + 2, 0);
        nib[1 * 4 + 0] = 0xAA; nib[1 * 4 + 3] = 0xFF;   // palette[1] = (0xAA, 0, 0, 0xFF)
        nib[2 * 4 + 1] = 0xBB; nib[2 * 4 + 3] = 0xFF;   // palette[2] = (0, 0xBB, 0, 0xFF)
        nib[3 * 4 + 2] = 0xCC; nib[3 * 4 + 3] = 0xFF;   // palette[3] = (0, 0, 0xCC, 0xFF)
        nib[64 + 0] = uint8_t(1 | (2 << 4));             // x=0 -> 1, x=1 -> 2
        nib[64 + 1] = uint8_t(3 | (15 << 4));            // x=2 -> 3, high nibble unused on w=3
        std::vector<uint8_t> out;
        expect(texture_subst::expand_paletted_to_rgba8(gfx::Format::P4, 3, 1, nib.data(), nib.size(), out) &&
                   out == std::vector<uint8_t>({0xAA, 0, 0, 0xFF, 0, 0xBB, 0, 0xFF, 0, 0, 0xCC, 0xFF}),
               "P4 nibble order: low nibble=even x, high nibble=odd x, odd-width trailing nibble ignored");
        expect(!texture_subst::expand_paletted_to_rgba8(gfx::Format::RGBA8, 2, 2, nib.data(), nib.size(), out),
               "expand_paletted_to_rgba8 rejects non-paletted format");
        expect(!texture_subst::expand_paletted_to_rgba8(gfx::Format::P4, 0, 2, nib.data(), nib.size(), out),
               "expand_paletted_to_rgba8 rejects zero width");
        expect(!texture_subst::expand_paletted_to_rgba8(gfx::Format::P4, 2, 0, nib.data(), nib.size(), out),
               "expand_paletted_to_rgba8 rejects zero height");
        expect(!texture_subst::expand_paletted_to_rgba8(gfx::Format::P4, 2, 2, nullptr, 100, out),
               "expand_paletted_to_rgba8 rejects null source");
    }

    // Mock device passthrough (GXM-like: texture_supported == true) vs CPU expand (D3D11-like: texture_supported == false).
    {
        std::vector<uint8_t> p4_payload, p4_rgba, p8_payload, p8_rgba;
        make_paletted_case(gfx::Format::P4, 15, 7, p4_payload, p4_rgba);
        make_paletted_case(gfx::Format::P8, 17, 9, p8_payload, p8_rgba);
        const fs::path pdata = root / "Paletted_Data";
        fs::create_directories(pdata);
        const std::string pdigest = write_paletted_pack(pdata / "radical-textures", p4_payload, p8_payload);
        write_text(pdata / texture_subst::kRequiredName, pdigest);
        expect(texture_subst::open_for_data(pdata.generic_string(), ""), "paletted pack opens");

        auto make_asset = [](int64_t id, const char* name, int w, int h) {
            serialize::unity::Texture2D a = asset(id, name);
            a.width = w;
            a.height = h;
            a.complete_image_size = uint32_t(w) * uint32_t(h) * 4;
            return a;
        };

        // 1. GXM-like device: receives raw Format::P4 / Format::P8 payload directly (zero CPU decode).
        MockPalettedDevice gxm_like;
        gxm_like.support_paletted = true;
        render::set_device_for_test(&gxm_like);
        {
            auto* t4 = new Texture2D();
            t4->width = 15;
            t4->height = 7;
            expect(texture_subst::load(*t4, "sharedassets0.assets", 10, make_asset(10, "p4_odd", 15, 7), nullptr) ==
                       Load::Loaded,
                   "GXM-like: P4 loads from pack");
            expect(t4->pixel_format == gfx::Format::P4 && t4->pixels == p4_payload,
                   "GXM-like: P4 stays raw paletted payload (zero CPU decode)");
            expect(t4->gpu() != nullptr && gxm_like.created.size() == 1 &&
                       gxm_like.created[0].format == gfx::Format::P4 && gxm_like.uploaded[0] == p4_payload,
                   "GXM-like: P4 uploads raw [palette | indices] to device");

            auto* t8 = new Texture2D();
            t8->width = 17;
            t8->height = 9;
            expect(texture_subst::load(*t8, "sharedassets0.assets", 11, make_asset(11, "p8_odd", 17, 9), nullptr) ==
                       Load::Loaded,
                   "GXM-like: P8 loads from pack");
            expect(t8->pixel_format == gfx::Format::P8 && t8->pixels == p8_payload,
                   "GXM-like: P8 stays raw paletted payload (zero CPU decode)");
            expect(t8->gpu() != nullptr && gxm_like.created.size() == 2 &&
                       gxm_like.created[1].format == gfx::Format::P8 && gxm_like.uploaded[1] == p8_payload,
                   "GXM-like: P8 uploads raw [palette | indices] to device");
        }

        // 2. D3D11-like device: expands P4 and P8 to RGBA8 on CPU at load time.
        MockPalettedDevice d3d_like;
        d3d_like.support_paletted = false;
        render::set_device_for_test(&d3d_like);
        {
            auto* t4 = new Texture2D();
            t4->width = 15;
            t4->height = 7;
            expect(texture_subst::load(*t4, "sharedassets0.assets", 10, make_asset(10, "p4_odd", 15, 7), nullptr) ==
                       Load::Loaded,
                   "D3D11-like: P4 loads from pack");
            expect(t4->pixel_format == gfx::Format::RGBA8 && t4->pixels == p4_rgba,
                   "D3D11-like: P4 expands to exact RGBA8 pixels");
            expect(t4->gpu() != nullptr && d3d_like.created.size() == 1 &&
                       d3d_like.created[0].format == gfx::Format::RGBA8 && d3d_like.uploaded[0] == p4_rgba,
                   "D3D11-like: P4 uploads expanded RGBA8 to device");

            auto* t8 = new Texture2D();
            t8->width = 17;
            t8->height = 9;
            expect(texture_subst::load(*t8, "sharedassets0.assets", 11, make_asset(11, "p8_odd", 17, 9), nullptr) ==
                       Load::Loaded,
                   "D3D11-like: P8 loads from pack");
            expect(t8->pixel_format == gfx::Format::RGBA8 && t8->pixels == p8_rgba,
                   "D3D11-like: P8 expands to exact RGBA8 pixels");
            expect(t8->gpu() != nullptr && d3d_like.created.size() == 2 &&
                       d3d_like.created[1].format == gfx::Format::RGBA8 && d3d_like.uploaded[1] == p8_rgba,
                   "D3D11-like: P8 uploads expanded RGBA8 to device");
        }
        render::set_device_for_test(nullptr);
        texture_subst::close();
    }

    // Pre-swizzled DXT1/DXT1A/DXT5 (kLayoutGxmSwizzled): GXM staged, GXM low-staging-memory fallback, GXM ordinary
    // upload (no double swizzle), and PC D3D11 unswizzled upload (preserving trailing PC mip levels).
    {
        class TestDeviceImage final : public gfx::DeviceImage {
        public:
            explicit TestDeviceImage(std::vector<uint8_t> buf) : buf_(std::move(buf)) {
                data_ = buf_.data();
                size_ = buf_.size();
            }

        private:
            std::vector<uint8_t> buf_;
        };

        struct SwizzleMockState {
            bool fail_staging_alloc = false;
            int staged_preswizzled_calls = 0;
            int staged_linear_calls = 0;
        };
        static SwizzleMockState g_mock_state;
        g_mock_state = {};

        class MockGxmSwizzleDevice final : public gfx::Device {
        public:
            bool reject_device_image = false;
            int upload_image_calls = 0;
            int update_texture_calls = 0;
            std::vector<std::vector<uint8_t>> uploaded_images;
            std::vector<std::pair<int, std::vector<uint8_t>>> updated_mips;

            static std::unique_ptr<gfx::DeviceImage> make_image(const gfx::TextureDesc& d, const uint8_t* chain,
                                                                size_t chain_bytes, DeviceImageInput input) {
                if (g_mock_state.fail_staging_alloc) return nullptr;
                const int w = std::max(1, d.width), h = std::max(1, d.height), mips = std::max(1, d.mips);
                const bool blk = gfx::is_block(d.format);
                const size_t eb = gfx::format_bytes(d.format);
                const size_t bytes = gfx::gxm::swizzled_image_bytes(w, h, mips, blk, eb);
                if (!bytes || chain_bytes < bytes) return nullptr;
                std::vector<uint8_t> buf(bytes);
                if (input == DeviceImageInput::GxmSwizzled) {
                    if (!blk) return nullptr;
                    g_mock_state.staged_preswizzled_calls++;
                    if (!gfx::gxm::write_preswizzled_image(buf.data(), buf.size(), w, h, mips, true, eb, chain,
                                                           chain_bytes))
                        return nullptr;
                } else {
                    g_mock_state.staged_linear_calls++;
                    if (!gfx::gxm::write_swizzled_image(buf.data(), buf.size(), w, h, mips, blk, eb, chain,
                                                        chain_bytes))
                        return nullptr;
                }
                return std::make_unique<TestDeviceImage>(std::move(buf));
            }

            DeviceImageFn device_image_fn() const override { return &make_image; }
            bool accepts_device_image_input(DeviceImageInput input) const override {
                return input == DeviceImageInput::GxmSwizzled;
            }
            bool upload_device_image(gfx::Texture* t, const gfx::DeviceImage& image) override {
                upload_image_calls++;
                if (reject_device_image || !t || !image.data()) return false;
                const int w = std::max(1, t->desc.width), h = std::max(1, t->desc.height);
                const bool blk = gfx::is_block(t->desc.format);
                const int levels = gfx::gxm::chain_levels(w, h, std::max(1, t->desc.mips));
                const size_t expected = gfx::gxm::chain_bytes(w, h, levels, blk, gfx::format_bytes(t->desc.format));
                if (image.size() != expected) return false;
                uploaded_images.emplace_back(image.data(), image.data() + image.size());
                return true;
            }
            std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& desc, const void*, size_t) override {
                auto t = std::make_unique<gfx::Texture>();
                t->desc = desc;
                return t;
            }
            void update_texture(gfx::Texture* t, int mip, const void* data, size_t) override {
                update_texture_calls++;
                if (!t || !data) return;
                const int mw = std::max(1, t->desc.width >> mip);
                const int mh = std::max(1, t->desc.height >> mip);
                const size_t n = gfx::image_size(t->desc.format, mw, mh);
                const auto* p = static_cast<const uint8_t*>(data);
                updated_mips.emplace_back(mip, std::vector<uint8_t>(p, p + n));
            }
            void generate_mips(gfx::Texture*) override {}
            std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind, size_t, const void*, gfx::BufferUsage) override {
                return nullptr;
            }
            bool update_buffer(gfx::Buffer*, const void*, size_t) override { return false; }
            bool write_buffer(gfx::Buffer*, size_t, const void*, size_t) override { return false; }
            uint64_t insert_fence() override { return 1; }
            bool fence_done(uint64_t) override { return true; }
            std::unique_ptr<gfx::Program> create_program(gfx::Stage, const void*, size_t,
                                                         const gfx::ProgramLayout*) override {
                return nullptr;
            }
            void set_render_target(gfx::Texture*, gfx::Texture*) override {}
            void target_size(int& w, int& h) const override { w = 64; h = 64; }
            void set_viewport(const gfx::Viewport&) override {}
            void set_scissor(const gfx::Viewport&) override {}
            void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
            void set_constants(gfx::Stage, int, const void*, size_t) override {}
            void set_texture(gfx::Stage, int, gfx::Texture*) override {}
            void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
            void draw(const gfx::DrawCall&) override {}
            void backbuffer_size(int& w, int& h) const override { w = 64; h = 64; }
            void resize(int, int) override {}
            void present(int) override {}
            bool pump_events() override { return true; }
            bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
            void copy_texture(gfx::Texture*, gfx::Texture*) override {}
        };

        class MockD3D11Device final : public gfx::Device {
        public:
            bool support_bc = true;
            int upload_image_calls = 0;
            std::vector<gfx::TextureDesc> created;
            std::vector<std::pair<int, std::vector<uint8_t>>> uploaded_mips;

            bool texture_supported(const gfx::TextureDesc& d) const override {
                if (gfx::is_block(d.format)) return support_bc;
                return d.format != gfx::Format::Unknown;
            }
            bool upload_device_image(gfx::Texture*, const gfx::DeviceImage&) override {
                upload_image_calls++;
                return false;
            }
            std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& desc, const void*, size_t) override {
                created.push_back(desc);
                auto t = std::make_unique<gfx::Texture>();
                t->desc = desc;
                return t;
            }
            void update_texture(gfx::Texture* t, int mip, const void* data, size_t) override {
                if (!t || !data) return;
                const int mw = std::max(1, t->desc.width >> mip);
                const int mh = std::max(1, t->desc.height >> mip);
                const size_t n = gfx::image_size(t->desc.format, mw, mh);
                const auto* p = static_cast<const uint8_t*>(data);
                uploaded_mips.emplace_back(mip, std::vector<uint8_t>(p, p + n));
            }
            void generate_mips(gfx::Texture*) override {}
            std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind, size_t, const void*, gfx::BufferUsage) override {
                return nullptr;
            }
            bool update_buffer(gfx::Buffer*, const void*, size_t) override { return false; }
            bool write_buffer(gfx::Buffer*, size_t, const void*, size_t) override { return false; }
            uint64_t insert_fence() override { return 1; }
            bool fence_done(uint64_t) override { return true; }
            std::unique_ptr<gfx::Program> create_program(gfx::Stage, const void*, size_t,
                                                         const gfx::ProgramLayout*) override {
                return nullptr;
            }
            void set_render_target(gfx::Texture*, gfx::Texture*) override {}
            void target_size(int& w, int& h) const override { w = 64; h = 64; }
            void set_viewport(const gfx::Viewport&) override {}
            void set_scissor(const gfx::Viewport&) override {}
            void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
            void set_constants(gfx::Stage, int, const void*, size_t) override {}
            void set_texture(gfx::Stage, int, gfx::Texture*) override {}
            void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
            void draw(const gfx::DrawCall&) override {}
            void backbuffer_size(int& w, int& h) const override { w = 64; h = 64; }
            void resize(int, int) override {}
            void present(int) override {}
            bool pump_events() override { return true; }
            bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
            void copy_texture(gfx::Texture*, gfx::Texture*) override {}
        };

        auto make_linear_pattern = [](size_t n, uint32_t seed) {
            std::vector<uint8_t> v(n);
            for (size_t i = 0; i < n; i++) {
                // Repeating structured pattern so LZ4 compresses well while every 8/16-byte block is unique.
                const size_t blk = i / 8;
                const size_t off = i % 8;
                v[i] = uint8_t((blk * 37u + off * 13u + seed) & 0xFFu);
            }
            return v;
        };

        auto make_preswizzled_full = [](int w, int h, int mips, size_t eb, const std::vector<uint8_t>& linear) {
            std::vector<uint8_t> swiz;
            expect(gfx::gxm::swizzled_image(w, h, mips, true, eb, linear.data(), linear.size(), swiz),
                   "make_preswizzled_full swizzled_image");
            std::vector<uint8_t> full = swiz;
            if (linear.size() > swiz.size())
                full.insert(full.end(), linear.begin() + ptrdiff_t(swiz.size()), linear.end());
            return std::make_pair(full, swiz);
        };

        struct Case {
            int64_t id;
            const char* name;
            uint8_t fmt;
            int32_t asset_tf;
            uint8_t layout;
            bool want_lz4;
            uint16_t sw, sh;
            uint8_t mips;
            std::vector<uint8_t> linear = {};
            std::vector<uint8_t> gxm_want = {};
            std::vector<uint8_t> stored = {};
            uint8_t codec = texture_subst::kCodecNone;
            uint64_t off = 0;
        };
        std::vector<Case> cases = {
            {100, "dxt1_sq_lz4", texture_subst::kDXT1, 4, texture_subst::kLayoutGxmSwizzled, true, 64, 64, 7},
            {101, "dxt5_land_lz4", texture_subst::kDXT5, 4, texture_subst::kLayoutGxmSwizzled, true, 64, 16, 7},
            {102, "dxt1a_port_raw", texture_subst::kDXT1A, 4, texture_subst::kLayoutGxmSwizzled, false, 16, 64, 7},
            {103, "dxt1_tiny_land", texture_subst::kDXT1, 4, texture_subst::kLayoutGxmSwizzled, false, 8, 4, 4},
            {104, "dxt5_tiny_port", texture_subst::kDXT5, 4, texture_subst::kLayoutGxmSwizzled, false, 4, 8, 4},
            {105, "dxt1_stage_big", texture_subst::kDXT1, 4, texture_subst::kLayoutGxmSwizzled, true, 1024, 512, 11},
            {106, "dxt5_linear_mix", texture_subst::kDXT5, 4, texture_subst::kLayoutLinear, false, 32, 32, 1},
            {107, "a8_linear_mix", texture_subst::kA8, texture_subst::kTextureFormatAlpha8,
             texture_subst::kLayoutLinear, false, 16, 16, 1},
        };
        std::vector<uint8_t> container;
        for (size_t ci = 0; ci < cases.size(); ci++) {
            Case& c = cases[ci];
            const size_t total = size_t(texture_subst::chain_bytes(c.fmt, c.sw, c.sh, c.mips));
            c.linear = make_linear_pattern(total, uint32_t(ci * 17 + 3));
            // For case 103 (tiny 8x4 DXT1), make mip 0 pure red blocks so BC-decode fallback can verify exact RGBA!
            if (c.id == 103) {
                for (size_t b = 0; b < 2; b++) {
                    c.linear[b * 8 + 0] = 0x00;
                    c.linear[b * 8 + 1] = 0xF8;  // RGB565 pure red
                    for (size_t k = 2; k < 8; k++) c.linear[b * 8 + k] = 0x00;
                }
            }
            std::vector<uint8_t> payload = c.linear;
            if (c.layout == texture_subst::kLayoutGxmSwizzled) {
                const size_t eb = (c.fmt == texture_subst::kDXT5) ? 16 : 8;
                auto [full, gxm_only] = make_preswizzled_full(c.sw, c.sh, c.mips, eb, c.linear);
                payload = std::move(full);
                c.gxm_want = std::move(gxm_only);
            }
            c.stored = payload;
            c.codec = texture_subst::kCodecNone;
            if (c.want_lz4) {
                std::vector<uint8_t> comp(size_t(LZ4_compressBound(int(payload.size()))));
                const int n = LZ4_compress_default(reinterpret_cast<const char*>(payload.data()),
                                                   reinterpret_cast<char*>(comp.data()), int(payload.size()),
                                                   int(comp.size()));
                if (n > 0 && size_t(n) < payload.size()) {
                    comp.resize(size_t(n));
                    c.stored = std::move(comp);
                    c.codec = texture_subst::kCodecLz4;
                }
            }
            c.off = container.size();
            container.insert(container.end(), c.stored.begin(), c.stored.end());
        }
        // Verify at least the large case actually used LZ4 compression.
        expect(cases[5].codec == texture_subst::kCodecLz4, "preswizzled large DXT1 case uses LZ4 compression");

        const fs::path sdata = root / "Preswizzle_Data";
        const fs::path spack = sdata / "radical-textures";
        fs::create_directories(spack);
        uint8_t own[32];
        sha256(kOwn.data(), kOwn.size(), own);
        W w;
        w.raw(reinterpret_cast<const uint8_t*>("RTXS"), 4);
        w.le(1, 4);
        w.le(0, 4);
        w.str("preswizzle build");
        w.le(1, 4);
        w.le(2, 4);
        w.le(cases.size(), 4);
        w.str("textures.bin");
        w.le(container.size(), 8);
        w.str("sharedassets0.assets");
        w.str("sharedassets0.assets.resS");
        for (const Case& c : cases) {
            w.le(0, 4);
            w.le(uint64_t(c.id), 8);
            w.str(c.name);
            w.le(c.sw, 4);
            w.le(c.sh, 4);
            w.le(uint32_t(c.asset_tf), 4);
            w.le(c.mips, 4);
            w.le(uint32_t(c.linear.size()), 4);
            w.le(texture_subst::kStream, 1);
            w.le(0, 1);
            w.le(0, 2);
            w.le(1, 4);
            w.le(uint64_t(c.id) * 100, 8);
            w.le(kOwn.size(), 8);
            w.raw(own, 32);
            w.le(c.fmt, 1);
            w.le(c.codec, 1);
            w.le(c.mips, 1);
            w.le(c.layout, 1);
            w.le(c.sw, 2);
            w.le(c.sh, 2);
            w.le(0, 4);
            w.le(c.off, 8);
            w.le(c.stored.size(), 8);
            uint8_t d[32];
            sha256(c.stored.data(), c.stored.size(), d);
            w.raw(d, 32);
        }
        std::ofstream(spack / "textures.bin", std::ios::binary)
            .write(reinterpret_cast<const char*>(container.data()), std::streamsize(container.size()));
        std::ofstream(spack / "manifest.bin", std::ios::binary)
            .write(reinterpret_cast<const char*>(w.b.data()), std::streamsize(w.b.size()));
        uint8_t md[32];
        sha256(w.b.data(), w.b.size(), md);
        write_text(sdata / texture_subst::kRequiredName, hex(md, 32) + "\n");

        auto make_case_asset = [](const Case& c) {
            serialize::unity::Texture2D a = asset(c.id, c.name);
            a.width = c.sw;
            a.height = c.sh;
            a.texture_format = c.asset_tf;
            a.mip_count = c.mips;
            a.complete_image_size = uint32_t(c.linear.size());
            return a;
        };

        expect(texture_subst::open_for_data(sdata.generic_string(), ""), "pre-swizzled mixed pack opens");

        // 1. GXM-like device: staged path (>= 256 KiB), low-staging-memory fallback, and ordinary uploads.
        {
            MockGxmSwizzleDevice gxm_dev;
            render::set_device_for_test(&gxm_dev);
            texture_subst::use_device(&gxm_dev);

            // 1a. Staged path on case 105 (1024x512 DXT1, 11 mips, LZ4, >= 256 KiB).
            const Case& big = cases[5];
            const long big_idx = texture_subst::find_listed("sharedassets0.assets", big.id, nullptr);
            bool stage_open = true;
            expect(big_idx >= 0 &&
                       texture_subst::prefetch_stored(big_idx, serialize::prefetch::generation().load(), &stage_open) &&
                       stage_open && texture_subst::staged_bytes() == big.gxm_want.size() &&
                       g_mock_state.staged_preswizzled_calls == 1 && g_mock_state.staged_linear_calls == 0,
                   "GXM staged: pre-swizzled DXT uses DeviceImageInput::GxmSwizzled without CPU swizzling");
            {
                auto* t = new Texture2D();
                t->width = big.sw;
                t->height = big.sh;
                expect(texture_subst::load(*t, "sharedassets0.assets", big.id, make_case_asset(big), nullptr) ==
                           Load::Loaded,
                       "GXM staged: load succeeds");
                expect(t->staged_image != nullptr && t->pixels.empty() && texture_subst::staged_bytes() == 0,
                       "GXM staged: consumes staged DeviceImage");
                expect(t->gpu() != nullptr && gxm_dev.upload_image_calls == 1 && gxm_dev.update_texture_calls == 0 &&
                           gxm_dev.uploaded_images.size() == 1 && gxm_dev.uploaded_images[0] == big.gxm_want,
                       "GXM staged: uploads exact GXM swizzled bytes via upload_device_image without update_texture");
            }

            // 1b. Low-staging-memory fallback: device_image_fn returns nullptr -> keeps pre-swizzled texels in heap ->
            // load() wraps in HeapDeviceImage -> upload_device_image gets exact GXM bytes without double swizzling!
            g_mock_state.fail_staging_alloc = true;
            stage_open = true;
            expect(texture_subst::prefetch_stored(big_idx, serialize::prefetch::generation().load(), &stage_open) &&
                       texture_subst::staged_bytes() == big.linear.size(),
                   "GXM low-staging fallback: falls back to decoded texels when staging alloc fails");
            {
                auto* t = new Texture2D();
                t->width = big.sw;
                t->height = big.sh;
                expect(texture_subst::load(*t, "sharedassets0.assets", big.id, make_case_asset(big), nullptr) ==
                           Load::Loaded,
                       "GXM low-staging fallback: load succeeds");
                expect(t->staged_image != nullptr && t->pixels.empty(),
                       "GXM low-staging fallback: wraps heap pre-swizzled bytes into DeviceImage");
                expect(t->gpu() != nullptr && gxm_dev.upload_image_calls == 2 && gxm_dev.update_texture_calls == 0 &&
                           gxm_dev.uploaded_images.size() == 2 && gxm_dev.uploaded_images[1] == big.gxm_want,
                       "GXM low-staging fallback: uploads exact GXM bytes via upload_device_image without double swizzle");
            }
            g_mock_state.fail_staging_alloc = false;

            // 1c. Ordinary uploads (no staging) for ALL cases: pre-swizzled go through upload_device_image, linear
            // mixed entries (DXT5 linear + A8 linear) go through update_texture.
            for (const Case& c : cases) {
                const int prev_img = gxm_dev.upload_image_calls;
                const int prev_upd = gxm_dev.update_texture_calls;
                auto* t = new Texture2D();
                t->width = c.sw;
                t->height = c.sh;
                expect(texture_subst::load(*t, "sharedassets0.assets", c.id, make_case_asset(c), nullptr) ==
                           Load::Loaded,
                       "GXM ordinary: load succeeds");
                expect(t->gpu() != nullptr, "GXM ordinary: gpu upload succeeds");
                if (c.layout == texture_subst::kLayoutGxmSwizzled) {
                    expect(gxm_dev.upload_image_calls == prev_img + 1 && gxm_dev.update_texture_calls == prev_upd &&
                               gxm_dev.uploaded_images.back() == c.gxm_want,
                           "GXM ordinary: pre-swizzled DXT uploads exact GXM bytes via upload_device_image only");
                } else {
                    expect(gxm_dev.upload_image_calls == prev_img && gxm_dev.update_texture_calls == prev_upd + 1 &&
                               gxm_dev.updated_mips.back().second == c.linear,
                           "GXM ordinary: linear mixed entry uploads through update_texture");
                }
            }

            // 1d. Adversarial: rejecting upload_device_image must not recurse infinitely (both without source and
            // with a real source-backed Texture2D hitting the guarded reload branch at texture.cpp:956-959).
            gxm_dev.reject_device_image = true;
            {
                auto* t = new Texture2D();
                t->width = cases[0].sw;
                t->height = cases[0].sh;
                expect(texture_subst::load(*t, "sharedassets0.assets", cases[0].id, make_case_asset(cases[0]), nullptr) ==
                           Load::Loaded,
                       "GXM reject guard: load succeeds");
                const int before = gxm_dev.upload_image_calls;
                expect(t->gpu() == nullptr && gxm_dev.upload_image_calls == before + 1 && !t->dirty,
                       "GXM reject guard (no source): failed upload_device_image terminates cleanly");
            }
            {
                // Minimal format-17 SerializedFile containing one Texture2D entry (class_id 28, path_id = cases[0].id)
                // so stream_upload -> load_bound_header reloads on the guarded retry and stops after 1 retry.
                auto push_be32 = [](std::vector<uint8_t>& v, uint32_t x) {
                    v.push_back(uint8_t(x >> 24));
                    v.push_back(uint8_t(x >> 16));
                    v.push_back(uint8_t(x >> 8));
                    v.push_back(uint8_t(x));
                };
                auto push_le32 = [](std::vector<uint8_t>& v, uint32_t x) {
                    v.push_back(uint8_t(x));
                    v.push_back(uint8_t(x >> 8));
                    v.push_back(uint8_t(x >> 16));
                    v.push_back(uint8_t(x >> 24));
                };
                auto push_le64 = [&](std::vector<uint8_t>& v, uint64_t x) {
                    push_le32(v, uint32_t(x));
                    push_le32(v, uint32_t(x >> 32));
                };
                std::vector<uint8_t> meta;
                const char* ver = "6000.0.60f1";
                meta.insert(meta.end(), ver, ver + std::strlen(ver) + 1);
                push_le32(meta, 5);
                meta.push_back(0);  // enable_type_tree = false
                push_le32(meta, 1);  // 1 type: Texture2D (28)
                push_le32(meta, 28);
                meta.push_back(0);
                meta.push_back(0xFF);
                meta.push_back(0xFF);
                for (int k = 0; k < 16; k++) meta.push_back(0);
                push_le32(meta, 1);  // 1 object
                while (meta.size() % 4) meta.push_back(0);
                push_le64(meta, uint64_t(cases[0].id));
                push_le32(meta, 0);  // rel_off
                push_le32(meta, 4);  // payload size
                push_le32(meta, 0);  // type index
                push_le32(meta, 0);  // script types
                push_le32(meta, 0);  // externals
                meta.push_back(0);
                const uint32_t data_off = (20u + uint32_t(meta.size()) + 15u) & ~15u;
                std::vector<uint8_t> sf_bytes;
                push_be32(sf_bytes, uint32_t(meta.size()));
                push_be32(sf_bytes, data_off + 4u);
                push_be32(sf_bytes, 17u);
                push_be32(sf_bytes, data_off);
                for (int k = 0; k < 4; k++) sf_bytes.push_back(0);
                sf_bytes.insert(sf_bytes.end(), meta.begin(), meta.end());
                sf_bytes.resize(data_off + 4u, 0);

                auto sf = serialize::SerializedFile::open(
                    std::make_unique<serialize::MemoryFile>(std::move(sf_bytes)), "sharedassets0.assets", nullptr);
                expect(sf != nullptr, "GXM reject guard (source-backed): synthetic SerializedFile opens");

                radical::test::set_env("RADICAL_TEXTURE_SUBST_REUSE_HEADER", "1");
                expect(texture_subst::open_for_data(sdata.generic_string(), ""),
                       "GXM reject guard (source-backed): reopen bound pack with header reuse");
                texture_subst::use_device(&gxm_dev);

                auto* t = new Texture2D();
                t->source = {sf.get(), cases[0].id};
                t->name = cases[0].name;
                t->width = cases[0].sw;
                t->height = cases[0].sh;
                t->texture_format = cases[0].asset_tf;
                t->mip_count = cases[0].mips;
                t->readable = false;
                texture_subst::remember_bound_header(*t, make_case_asset(cases[0]));

                const int before = gxm_dev.upload_image_calls;
                expect(t->gpu() == nullptr && gxm_dev.upload_image_calls == before + 2 && !t->dirty && !t->tex &&
                           !t->staged_image && t->stored_width == 0 && t->source_loaded,
                       "GXM reject guard (source-backed): retries once via reload branch then aborts cleanly");
                t->source = {};

                radical::test::set_env("RADICAL_TEXTURE_SUBST_REUSE_HEADER", "");
                expect(texture_subst::open_for_data(sdata.generic_string(), ""),
                       "GXM reject guard (source-backed): reopen bound pack with default settings");
            }
            texture_subst::use_device(nullptr);
            render::set_device_for_test(nullptr);
        }

        // 2. PC D3D11-like device: restores exact linear block row order across ALL mips including trailing PC levels.
        {
            MockD3D11Device d3d_dev;
            render::set_device_for_test(&d3d_dev);
            texture_subst::use_device(&d3d_dev);

            // Also test staged prefetch on PC (device_image_fn == nullptr -> State::Kind::Texels -> unswizzled in load).
            const long big_idx = texture_subst::find_listed("sharedassets0.assets", cases[5].id, nullptr);
            bool stage_open = true;
            expect(big_idx >= 0 &&
                       texture_subst::prefetch_stored(big_idx, serialize::prefetch::generation().load(), &stage_open) &&
                       texture_subst::staged_bytes() == cases[5].linear.size(),
                   "D3D11 staged: prefetches decoded texels");

            for (const Case& c : cases) {
                d3d_dev.uploaded_mips.clear();
                auto* t = new Texture2D();
                t->width = c.sw;
                t->height = c.sh;
                expect(texture_subst::load(*t, "sharedassets0.assets", c.id, make_case_asset(c), nullptr) ==
                           Load::Loaded,
                       "D3D11: load succeeds");
                expect(t->staged_image == nullptr && t->pixels == c.linear,
                       "D3D11: restores exact linear mip chain including trailing PC levels");
                expect(t->gpu() != nullptr && d3d_dev.upload_image_calls == 0 &&
                           int(d3d_dev.uploaded_mips.size()) == int(c.mips),
                       "D3D11: uploads every mip via update_texture");
                // Reassemble all uploaded mips and confirm exact byte-for-byte match with original linear chain.
                std::vector<uint8_t> got;
                for (int m = 0; m < int(c.mips); m++) {
                    expect(d3d_dev.uploaded_mips[size_t(m)].first == m, "D3D11: mip index order");
                    const auto& mb = d3d_dev.uploaded_mips[size_t(m)].second;
                    got.insert(got.end(), mb.begin(), mb.end());
                }
                expect(got == c.linear, "D3D11: uploaded mips match original linear bytes byte-for-byte");
            }

            // 2b. D3D11-like device without BC support: unswizzles first, then CPU bc::decode produces exact red RGBA8.
            d3d_dev.support_bc = false;
            d3d_dev.uploaded_mips.clear();
            {
                const Case& c = cases[3];  // 8x4 DXT1 pure red mip 0
                auto* t = new Texture2D();
                t->width = c.sw;
                t->height = c.sh;
                expect(texture_subst::load(*t, "sharedassets0.assets", c.id, make_case_asset(c), nullptr) ==
                           Load::Loaded,
                       "D3D11 no-BC: load succeeds");
                expect(t->gpu() != nullptr && !d3d_dev.uploaded_mips.empty(), "D3D11 no-BC: decodes and uploads");
                const auto& mip0 = d3d_dev.uploaded_mips[0].second;
                bool all_red = mip0.size() == 8 * 4 * 4;
                for (size_t i = 0; all_red && i < mip0.size(); i += 4)
                    all_red = mip0[i] == 255 && mip0[i + 1] == 0 && mip0[i + 2] == 0 && mip0[i + 3] == 255;
                expect(all_red, "D3D11 no-BC: decoded unswizzled DXT1 mip 0 is exact pure red RGBA8");
            }

            texture_subst::use_device(nullptr);
            render::set_device_for_test(nullptr);
        }
        texture_subst::close();
    }

    // Cross-language golden SHA-256 parity: C++ gxm_image.h matches Python tools/texture-subst/subst.py byte for byte
    // across square, landscape, portrait, tiny mips, multi-square tiled paths, and trailing PC levels.
    {
        struct Golden {
            int w, h, mips;
            size_t eb;
            const char* full_sha256;
            const char* gxm_sha256;
        };
        const Golden goldens[] = {
            {64, 64, 7, 8, "aa9c02eec80a7a70e5df621f54da088104e93933788b1a526fded01d6bd499c3",
             "aa9c02eec80a7a70e5df621f54da088104e93933788b1a526fded01d6bd499c3"},
            {64, 16, 7, 16, "464a43eb6d3c5c8edd0c3c149cd3bcf5d7923a0fce37f8c2b859352f575234e7",
             "d27eca8ab405d89da06500b4dc31e492f2a13385581c827f74fa9295d304dab2"},
            {16, 64, 7, 8, "b161886903bb827f5a8a1c30da301ab49f670d94a41562a2ec83db5323c4bc2e",
             "c4015f14372e025ba965c0f6e1cf4dc1395ff1daf5e1d8fe71c61920f02fca66"},
            {256, 64, 9, 8, "0e739538767e5226d2431ff6288f0b41aa478d7ad183b611b5a2362a9b6ae0c2",
             "9912b1fb52cc17e5d8ee6371ad4b8d329590a981496cabc65dfdb67bda271dc1"},
            {64, 256, 9, 16, "2c116510ffe758596a44090188b8fe8fd86fcbaa3c51cf021a9b6799f192b007",
             "58f2c3b1035c29bbf517810794ab69a0ae58058066391f683e24749591ece62e"},
            {8, 4, 4, 8, "3b595cf703330a69950b9a8c1e4094173aed964009d841922d60e9b011d2cb83",
             "82b0cdcba1f8de1a1f79a7ba07fd1277c790776d3f7f58b985f0e6019e586296"},
            {4, 8, 4, 16, "f261d82db34b8971042fd779c17ad06c5fab7592ac29e7563c4e5761139a205e",
             "fc134a3ea0e6c07d4df416a6751701becfd8675a944dd57ed6a5bfbed3b38a3e"},
        };
        for (const Golden& g : goldens) {
            const size_t total = gfx::gxm::chain_bytes(g.w, g.h, g.mips, true, g.eb);
            std::vector<uint8_t> linear(total);
            for (size_t i = 0; i < total; i++) linear[i] = uint8_t((uint32_t(i) * 2654435761u) >> 13);
            std::vector<uint8_t> gxm_only;
            expect(gfx::gxm::swizzled_image(g.w, g.h, g.mips, true, g.eb, linear.data(), linear.size(), gxm_only),
                   "golden parity: swizzled_image");
            std::vector<uint8_t> full = gxm_only;
            if (linear.size() > gxm_only.size())
                full.insert(full.end(), linear.begin() + ptrdiff_t(gxm_only.size()), linear.end());
            uint8_t df[32], dg[32];
            sha256(full.data(), full.size(), df);
            sha256(gxm_only.data(), gxm_only.size(), dg);
            expect(hex(df, 32) == g.full_sha256, "golden parity: full chain matches Python subst.py SHA-256");
            expect(hex(dg, 32) == g.gxm_sha256, "golden parity: GXM image matches Python subst.py SHA-256");
            std::vector<uint8_t> restored;
            expect(gfx::gxm::unswizzled_chain(g.w, g.h, g.mips, true, g.eb, full.data(), full.size(), restored) &&
                       restored == linear,
                   "golden parity: unswizzled_chain round-trips exact linear bytes");
        }
    }

    // UnityFS / Addressables bundled Texture2D: source.file->name() is "CAB-deadbeef" and m_StreamData.path is
    // "archive:/CAB-deadbeef/CAB-deadbeef.resS", while manifest.bin stores normalized "CAB-deadbeef.resS".
    {
        const fs::path bdata = root / "Bundle_Data";
        const fs::path bpack = bdata / "radical-textures";
        fs::create_directories(bpack);

        const std::vector<uint8_t> stored_a(2 * 2 * 4, 0x55);
        const std::vector<uint8_t> stored_r(2 * 2 * 4, 0xAA);
        std::vector<uint8_t> container;
        container.insert(container.end(), stored_a.begin(), stored_a.end());
        container.insert(container.end(), stored_r.begin(), stored_r.end());

        uint8_t own[32];
        sha256(kOwn.data(), kOwn.size(), own);

        W bw;
        bw.raw(reinterpret_cast<const uint8_t*>("RTXS"), 4);
        bw.le(1, 4);
        bw.le(0, 4);
        bw.str("bundle build");
        bw.le(1, 4);  // 1 container
        bw.le(2, 4);  // 2 names: CAB-deadbeef, CAB-deadbeef.resS
        bw.le(2, 4);  // 2 textures
        bw.str("textures.bin");
        bw.le(container.size(), 8);
        bw.str("CAB-deadbeef");
        bw.str("CAB-deadbeef.resS");
        struct BT {
            int64_t id;
            const char* name;
            uint8_t flags;
            uint64_t stream_off;
            uint64_t cont_off;
            size_t cont_size;
        };
        const BT bts[] = {
            {42, "bundle_tex", 0, 128, 0, stored_a.size()},
            {43, "bundle_readable", texture_subst::kApprovedReadable, 256, stored_a.size(), stored_r.size()},
        };
        for (const BT& bt : bts) {
            bw.le(0, 4);  // file = CAB-deadbeef
            bw.le(uint64_t(bt.id), 8);
            bw.str(bt.name);
            bw.le(4, 4);
            bw.le(2, 4);
            bw.le(4, 4);  // RGBA32
            bw.le(1, 4);
            bw.le(32, 4);
            bw.le(texture_subst::kStream, 1);
            bw.le(bt.flags, 1);
            bw.le(0, 2);
            bw.le(1, 4);  // stream_file = CAB-deadbeef.resS
            bw.le(bt.stream_off, 8);
            bw.le(kOwn.size(), 8);
            bw.raw(own, 32);
            bw.le(texture_subst::kRGBA8, 1);
            bw.le(texture_subst::kCodecNone, 1);
            bw.le(1, 1);
            bw.le(0, 1);
            bw.le(2, 2);
            bw.le(2, 2);
            bw.le(0, 4);
            bw.le(bt.cont_off, 8);
            bw.le(bt.cont_size, 8);
            uint8_t d[32];
            sha256(container.data() + bt.cont_off, bt.cont_size, d);
            bw.raw(d, 32);
        }
        std::ofstream(bpack / "textures.bin", std::ios::binary)
            .write(reinterpret_cast<const char*>(container.data()), std::streamsize(container.size()));
        std::ofstream(bpack / "manifest.bin", std::ios::binary)
            .write(reinterpret_cast<const char*>(bw.b.data()), std::streamsize(bw.b.size()));
        uint8_t bmd[32];
        sha256(bw.b.data(), bw.b.size(), bmd);
        const std::string bdigest = hex(bmd, 32);

        auto make_bundle_asset = [](const std::string& name, const std::string& stream_path, uint64_t stream_off,
                                    uint64_t stream_size, bool readable = false) {
            serialize::unity::Texture2D a;
            a.name = name;
            a.width = 4;
            a.height = 2;
            a.texture_format = 4;
            a.mip_count = 1;
            a.complete_image_size = 32;
            a.is_readable = readable;
            a.stream_data.path = stream_path;
            a.stream_data.offset = stream_off;
            a.stream_data.size = stream_size;
            return a;
        };

        auto bundle_load = [](const std::string& file, int64_t id, const serialize::unity::Texture2D& a,
                              std::vector<uint8_t> own_bytes, std::vector<uint8_t>* pixels_out = nullptr) {
            Texture2D tex;
            tex.readable = a.is_readable;
            const Load r = texture_subst::load(tex, file, id, a, [&](uint8_t out_sha256[32]) {
                if (own_bytes.empty()) return false;
                sha256(own_bytes.data(), own_bytes.size(), out_sha256);
                return true;
            });
            if (pixels_out) *pixels_out = tex.pixels;
            return r;
        };

        // 1. Unbound pack: lookup by CAB-* name (case-insensitive) and archive:/ stream normalization.
        expect(texture_subst::open_for_data(bdata.generic_string(), ""), "bundle pack opens unbound");
        int bw_out = 0, bh_out = 0, bm_out = 0;
        gfx::Format bf_out = gfx::Format::Unknown;
        uint32_t bc_out = 99;
        uint64_t bo_out = 99, bs_out = 99;
        expect(texture_subst::find_listed("CAB-deadbeef", 42, nullptr) >= 0 &&
                   texture_subst::find_listed("cab-DEADBEEF", 42, nullptr) >= 0,
               "bundle CAB-* find_listed matches case-insensitively");
        expect(texture_subst::stored_size("CAB-deadbeef", 42, bw_out, bh_out) && bw_out == 2 && bh_out == 2,
               "bundle CAB-* stored_size");
        expect(texture_subst::stored_desc("CAB-deadbeef", 42, bw_out, bh_out, bf_out, bm_out) &&
                   bf_out == gfx::Format::RGBA8 && bm_out == 1,
               "bundle CAB-* stored_desc");
        expect(texture_subst::stored_location("CAB-deadbeef", 42, bc_out, bo_out, &bs_out) && bc_out == 0 &&
                   bo_out == 0 && bs_out == stored_a.size(),
               "bundle CAB-* stored_location");

        std::vector<uint8_t> got_px;
        const auto ba = make_bundle_asset("bundle_tex", "archive:/CAB-deadbeef/CAB-deadbeef.resS", 128, kOwn.size());
        expect(bundle_load("CAB-deadbeef", 42, ba, kOwn, &got_px) == Load::Loaded && got_px == stored_a,
               "bundle archive:/ stream matches normalized manifest stream_name");
        expect(bundle_load("cab-deadbeef", 42,
                           make_bundle_asset("bundle_tex", "ARCHIVE:/CAB-deadbeef/CAB-deadbeef.resS", 128,
                                             kOwn.size()),
                           kOwn) == Load::Loaded,
               "bundle ARCHIVE:/ uppercase scheme matches");
        expect(bundle_load("CAB-deadbeef", 42,
                           make_bundle_asset("bundle_tex", "archive:\\CAB-deadbeef\\CAB-deadbeef.resS", 128,
                                             kOwn.size()),
                           kOwn) == Load::Loaded,
               "bundle archive:\\ backslash path matches");
        expect(bundle_load("CAB-deadbeef", 42,
                           make_bundle_asset("bundle_tex", "archive:/CAB-deadbeef/nested/CAB-deadbeef.resS", 128,
                                             kOwn.size()),
                           kOwn) == Load::Loaded,
               "bundle nested archive:/ path matches basename");
        expect(bundle_load("CAB-deadbeef", 42,
                           make_bundle_asset("bundle_tex", "CAB-deadbeef.resS", 128, kOwn.size()), kOwn) ==
                   Load::Loaded,
               "bundle already-normalized stream_name matches");

        // Approved readable bundled Texture2D also normalizes archive:/ stream paths.
        const auto br =
            make_bundle_asset("bundle_readable", "archive:/CAB-deadbeef/CAB-deadbeef.resS", 256, kOwn.size(), true);
        expect(texture_subst::approved_readable("CAB-deadbeef", 43, br),
               "bundle approved_readable matches archive:/ stream path");
        expect(bundle_load("CAB-deadbeef", 43, br, kOwn, &got_px) == Load::Loaded && got_px == stored_r,
               "bundle approved readable loads from pack");

        // Real mismatches on bundled Texture2Ds must still be refused.
        expect(bundle_load("CAB-deadbeef", 42,
                           make_bundle_asset("bundle_tex", "archive:/CAB-deadbeef/CAB-other.resS", 128,
                                             kOwn.size()),
                           kOwn) == Load::Mismatch,
               "bundle mismatch: wrong archive:/ stream basename refused");
        expect(bundle_load("CAB-deadbeef", 42,
                           make_bundle_asset("bundle_tex", "archive:/CAB-deadbeef/", 128, kOwn.size()), kOwn) ==
                   Load::Mismatch,
               "bundle mismatch: degenerate trailing-slash archive:/ refused");
        expect(bundle_load("CAB-deadbeef", 42,
                           make_bundle_asset("bundle_tex", "archive:/CAB-deadbeef/CAB-deadbeef.resS", 129,
                                             kOwn.size()),
                           kOwn) == Load::Mismatch,
               "bundle mismatch: wrong stream offset refused");
        expect(bundle_load("CAB-deadbeef", 42,
                           make_bundle_asset("bundle_tex", "archive:/CAB-deadbeef/CAB-deadbeef.resS", 128,
                                             kOwn.size() + 1),
                           kOwn) == Load::Mismatch,
               "bundle mismatch: wrong stream size refused");
        expect(bundle_load("CAB-deadbeef", 42,
                           make_bundle_asset("wrong_name", "archive:/CAB-deadbeef/CAB-deadbeef.resS", 128,
                                             kOwn.size()),
                           kOwn) == Load::Mismatch,
               "bundle mismatch: wrong asset name refused");
        expect(bundle_load("CAB-deadbeef", 42, ba, {9, 9, 9}) == Load::Mismatch,
               "bundle mismatch: wrong source SHA-256 refused");
        expect(!texture_subst::approved_readable(
                   "CAB-deadbeef", 43,
                   make_bundle_asset("bundle_readable", "archive:/CAB-deadbeef/CAB-other.resS", 256, kOwn.size(),
                                     true)),
               "bundle approved_readable refuses mismatched archive:/ stream");

        // 2. Bound pack + remember_bound_header / load_bound_header with a CAB-deadbeef SerializedFile.
        write_text(bdata / texture_subst::kRequiredName, bdigest + "\n");
        expect(texture_subst::open_for_data(bdata.generic_string(), ""), "bundle pack opens bound");
        std::vector<uint8_t> cab_bytes(64);
        cab_bytes[3] = 44;
        cab_bytes[7] = 64;
        cab_bytes[11] = 17;
        cab_bytes[15] = 64;
        auto cab_sf = serialize::SerializedFile::open(std::make_unique<serialize::MemoryFile>(std::move(cab_bytes)),
                                                      "CAB-deadbeef", nullptr);
        expect(cab_sf != nullptr, "synthetic CAB-deadbeef SerializedFile opens");
        if (cab_sf) {
            Texture2D btex;
            btex.source = {cab_sf.get(), 42};
            btex.name = "bundle_tex";
            btex.width = 4;
            btex.height = 2;
            btex.texture_format = 4;
            btex.mip_count = 1;
            btex.readable = false;
            texture_subst::remember_bound_header(btex, ba);
            expect(texture_subst::load_bound_header(btex) == Load::Loaded && btex.pixels == stored_a,
                   "bundle bound header reuse matches archive:/ stream and loads stored bytes");

            // Mismatched archive:/ stream name invalidates bound header cache.
            texture_subst::remember_bound_header(
                btex, make_bundle_asset("bundle_tex", "archive:/CAB-deadbeef/CAB-other.resS", 128, kOwn.size()));
            expect(texture_subst::load_bound_header(btex) == Load::NotListed,
                   "bundle bound header reuse rejects mismatched archive:/ stream");
        }
        texture_subst::close();
    }

    // OOM read-ahead eviction (try_drop_prefetched_for_oom) + low-C-heap decode scratch fallback (Linear & GxmSwizzled).
    {
        static int g_live_test_images = 0;
        class TrackedDeviceImage final : public gfx::DeviceImage {
        public:
            explicit TrackedDeviceImage(std::vector<uint8_t> buf) : buf_(std::move(buf)) {
                data_ = buf_.data();
                size_ = buf_.size();
                g_live_test_images++;
            }
            ~TrackedDeviceImage() override { g_live_test_images--; }

        private:
            std::vector<uint8_t> buf_;
        };

        class MockScratchDevice final : public gfx::Device {
        public:
            bool fail_scratch = false;
            size_t max_single_scratch_bytes = SIZE_MAX;
            int max_simultaneous_scratch_blocks = INT_MAX;
            bool support_paletted = true;
            bool support_bc7 = true;
            int scratch_alloc_calls = 0;
            int create_texture_calls = 0;
            int upload_image_calls = 0;
            int update_texture_calls = 0;
            std::vector<size_t> scratch_alloc_sizes;
            std::vector<std::vector<uint8_t>> uploaded_images;
            std::vector<std::pair<int, std::vector<uint8_t>>> updated_mips;

            static std::unique_ptr<gfx::DeviceImage> make_staged_image(const gfx::TextureDesc& d, const uint8_t* chain,
                                                                       size_t chain_bytes, DeviceImageInput input) {
                const int w = std::max(1, d.width), h = std::max(1, d.height), mips = std::max(1, d.mips);
                const bool blk = gfx::is_block(d.format);
                const size_t eb = gfx::format_bytes(d.format);
                const size_t bytes = gfx::gxm::swizzled_image_bytes(w, h, mips, blk, eb);
                if (!bytes || chain_bytes < bytes) return nullptr;
                std::vector<uint8_t> buf(bytes);
                if (input == DeviceImageInput::GxmSwizzled) {
                    if (!blk || !gfx::gxm::write_preswizzled_image(buf.data(), buf.size(), w, h, mips, true, eb, chain,
                                                                   chain_bytes))
                        return nullptr;
                } else {
                    if (!gfx::gxm::write_swizzled_image(buf.data(), buf.size(), w, h, mips, blk, eb, chain, chain_bytes))
                        return nullptr;
                }
                return std::make_unique<TrackedDeviceImage>(std::move(buf));
            }

            DeviceImageFn device_image_fn() const override { return &make_staged_image; }
            bool accepts_device_image_input(DeviceImageInput input) const override {
                return input == DeviceImageInput::GxmSwizzled;
            }
            bool texture_supported(const gfx::TextureDesc& d) const override {
                if (d.format == gfx::Format::BC7) return support_bc7;
                if (gfx::is_paletted(d.format)) return support_paletted && !d.render_target && d.mips == 1;
                return d.format != gfx::Format::Unknown;
            }
            std::unique_ptr<gfx::DeviceImage> alloc_texture_decode_scratch(size_t bytes) override {
                scratch_alloc_calls++;
                scratch_alloc_sizes.push_back(bytes);
                if (fail_scratch || !bytes || bytes > max_single_scratch_bytes ||
                    g_live_test_images >= max_simultaneous_scratch_blocks)
                    return nullptr;
                return std::make_unique<TrackedDeviceImage>(std::vector<uint8_t>(bytes, 0));
            }
            bool upload_device_image(gfx::Texture* t, const gfx::DeviceImage& image) override {
                upload_image_calls++;
                if (!t || !image.data()) return false;
                const int w = std::max(1, t->desc.width), h = std::max(1, t->desc.height);
                const bool blk = gfx::is_block(t->desc.format);
                const int levels = gfx::gxm::chain_levels(w, h, std::max(1, t->desc.mips));
                const size_t expected = gfx::gxm::chain_bytes(w, h, levels, blk, gfx::format_bytes(t->desc.format));
                if (image.size() != expected) return false;
                uploaded_images.emplace_back(image.data(), image.data() + image.size());
                return true;
            }
            std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& desc, const void*, size_t) override {
                create_texture_calls++;
                auto t = std::make_unique<gfx::Texture>();
                t->desc = desc;
                return t;
            }
            void update_texture(gfx::Texture* t, int mip, const void* data, size_t) override {
                update_texture_calls++;
                if (!t || !data) return;
                const int mw = std::max(1, t->desc.width >> mip);
                const int mh = std::max(1, t->desc.height >> mip);
                const size_t n = gfx::image_size(t->desc.format, mw, mh);
                const auto* p = static_cast<const uint8_t*>(data);
                updated_mips.emplace_back(mip, std::vector<uint8_t>(p, p + n));
            }
            void generate_mips(gfx::Texture*) override {}
            std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind, size_t, const void*, gfx::BufferUsage) override {
                return nullptr;
            }
            bool update_buffer(gfx::Buffer*, const void*, size_t) override { return false; }
            bool write_buffer(gfx::Buffer*, size_t, const void*, size_t) override { return false; }
            uint64_t insert_fence() override { return 1; }
            bool fence_done(uint64_t) override { return true; }
            std::unique_ptr<gfx::Program> create_program(gfx::Stage, const void*, size_t,
                                                         const gfx::ProgramLayout*) override {
                return nullptr;
            }
            void set_render_target(gfx::Texture*, gfx::Texture*) override {}
            void target_size(int& w, int& h) const override { w = 64; h = 64; }
            void set_viewport(const gfx::Viewport&) override {}
            void set_scissor(const gfx::Viewport&) override {}
            void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
            void set_constants(gfx::Stage, int, const void*, size_t) override {}
            void set_texture(gfx::Stage, int, gfx::Texture*) override {}
            void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
            void draw(const gfx::DrawCall&) override {}
            void backbuffer_size(int& w, int& h) const override { w = 64; h = 64; }
            void resize(int, int) override {}
            void present(int) override {}
            bool pump_events() override { return true; }
            bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
            void copy_texture(gfx::Texture*, gfx::Texture*) override {}
        };

        // Build a synthetic pack with:
        //   - 40 small stored entries (path IDs 1..40) to test multi-batch (>32) OOM eviction + Busy skipping;
        //   - 2 large (>= 512 KiB) LZ4-compressed DXT5 mipmapped textures: Linear (50) & GxmSwizzled (51);
        //   - 1 small (< 512 KiB) LZ4-compressed Linear DXT5 texture (52);
        //   - 1 large (>= 512 KiB) LZ4-compressed Linear P8 paletted texture (53).
        struct Entry {
            int64_t id;
            std::string name;
            uint8_t fmt;
            uint8_t layout;
            uint16_t sw, sh;
            uint8_t mips;
            std::vector<uint8_t> linear;
            std::vector<uint8_t> gxm_want;
            std::vector<uint8_t> stored;
            uint8_t codec = texture_subst::kCodecNone;
            uint64_t off = 0;
        };
        auto lz4_compress = [](const std::vector<uint8_t>& raw) {
            std::vector<uint8_t> comp(size_t(LZ4_compressBound(int(raw.size()))));
            const int n = LZ4_compress_default(reinterpret_cast<const char*>(raw.data()),
                                               reinterpret_cast<char*>(comp.data()), int(raw.size()), int(comp.size()));
            expect(n > 0 && size_t(n) < raw.size(), "scratch test: LZ4 compresses structured payload");
            comp.resize(size_t(std::max(0, n)));
            return comp;
        };
        auto make_pattern = [](size_t n, uint32_t seed) {
            std::vector<uint8_t> v(n);
            for (size_t i = 0; i < n; i++) {
                // Repeating 4 KiB periodic pattern so LZ4 compresses cleanly while every block has distinct bytes.
                const size_t p = i & 4095u;
                v[i] = uint8_t(((p / 16u) * 29u + (p % 16u) * 13u + seed) & 0xFFu);
            }
            return v;
        };

        std::vector<Entry> entries;
        for (int k = 1; k <= 40; k++) {
            Entry e;
            e.id = k;
            e.name = "small_" + std::to_string(k);
            e.fmt = texture_subst::kRGBA8;
            e.layout = texture_subst::kLayoutLinear;
            e.sw = 8;
            e.sh = 8;
            e.mips = 1;
            e.linear.assign(8 * 8 * 4, uint8_t(k));
            e.stored = e.linear;
            e.codec = texture_subst::kCodecNone;
            entries.push_back(std::move(e));
        }
        // Entry 50: 1024x512 Linear DXT5, 11 mips (~683 KiB >= 512 KiB), LZ4.
        {
            Entry e;
            e.id = 50;
            e.name = "big_linear_dxt5";
            e.fmt = texture_subst::kDXT5;
            e.layout = texture_subst::kLayoutLinear;
            e.sw = 1024;
            e.sh = 512;
            e.mips = 11;
            e.linear = make_pattern(size_t(texture_subst::chain_bytes(e.fmt, e.sw, e.sh, e.mips)), 11);
            e.stored = lz4_compress(e.linear);
            e.codec = texture_subst::kCodecLz4;
            entries.push_back(std::move(e));
        }
        // Entry 51: 1024x512 GxmSwizzled DXT5, 11 mips (~683 KiB >= 512 KiB), LZ4 (includes trailing PC mips).
        {
            Entry e;
            e.id = 51;
            e.name = "big_swiz_dxt5";
            e.fmt = texture_subst::kDXT5;
            e.layout = texture_subst::kLayoutGxmSwizzled;
            e.sw = 1024;
            e.sh = 512;
            e.mips = 11;
            e.linear = make_pattern(size_t(texture_subst::chain_bytes(e.fmt, e.sw, e.sh, e.mips)), 23);
            expect(gfx::gxm::swizzled_image(e.sw, e.sh, e.mips, true, 16, e.linear.data(), e.linear.size(), e.gxm_want),
                   "scratch test: swizzle big DXT5");
            std::vector<uint8_t> full = e.gxm_want;
            if (e.linear.size() > e.gxm_want.size())
                full.insert(full.end(), e.linear.begin() + ptrdiff_t(e.gxm_want.size()), e.linear.end());
            e.stored = lz4_compress(full);
            e.codec = texture_subst::kCodecLz4;
            entries.push_back(std::move(e));
        }
        // Entry 52: 64x64 Linear DXT5, 1 mip (4 KiB < 512 KiB), LZ4.
        {
            Entry e;
            e.id = 52;
            e.name = "small_lz4_dxt5";
            e.fmt = texture_subst::kDXT5;
            e.layout = texture_subst::kLayoutLinear;
            e.sw = 64;
            e.sh = 64;
            e.mips = 1;
            e.linear = make_pattern(size_t(texture_subst::chain_bytes(e.fmt, e.sw, e.sh, e.mips)), 37);
            e.stored = lz4_compress(e.linear);
            e.codec = texture_subst::kCodecLz4;
            entries.push_back(std::move(e));
        }
        // Entry 53: 1024x512 Linear P8 paletted, 1 mip (~513 KiB >= 512 KiB), LZ4.
        std::vector<uint8_t> p8_want_rgba;
        {
            Entry e;
            e.id = 53;
            e.name = "big_linear_p8";
            e.fmt = texture_subst::kP8_ABGR;
            e.layout = texture_subst::kLayoutLinear;
            e.sw = 1024;
            e.sh = 512;
            e.mips = 1;
            make_paletted_case(gfx::Format::P8, e.sw, e.sh, e.linear, p8_want_rgba);
            e.stored = lz4_compress(e.linear);
            e.codec = texture_subst::kCodecLz4;
            entries.push_back(std::move(e));
        }
        // Entry 54: 512x256 Linear RGBA8, 1 mip (512 KiB >= 256 KiB), uncompressed (kCodecNone).
        {
            Entry e;
            e.id = 54;
            e.name = "big_raw_rgba8";
            e.fmt = texture_subst::kRGBA8;
            e.layout = texture_subst::kLayoutLinear;
            e.sw = 512;
            e.sh = 256;
            e.mips = 1;
            e.linear = make_pattern(size_t(512) * 256 * 4, 53);
            e.stored = e.linear;
            e.codec = texture_subst::kCodecNone;
            entries.push_back(std::move(e));
        }
        // Entry 55: 512x512 Linear DXT5, 1 mip (256 KiB = 0.25 MiB, matching Vita's CDRAM granule), LZ4.
        {
            Entry e;
            e.id = 55;
            e.name = "atlas_256k_dxt5";
            e.fmt = texture_subst::kDXT5;
            e.layout = texture_subst::kLayoutLinear;
            e.sw = 512;
            e.sh = 512;
            e.mips = 1;
            e.linear = make_pattern(size_t(texture_subst::chain_bytes(e.fmt, e.sw, e.sh, e.mips)), 71);
            e.stored = lz4_compress(e.linear);
            e.codec = texture_subst::kCodecLz4;
            entries.push_back(std::move(e));
        }

        std::vector<uint8_t> container;
        for (Entry& e : entries) {
            e.off = container.size();
            container.insert(container.end(), e.stored.begin(), e.stored.end());
        }
        const fs::path oom_data = root / "OomScratch_Data";
        const fs::path oom_pack = oom_data / "radical-textures";
        fs::create_directories(oom_pack);
        uint8_t own[32];
        sha256(kOwn.data(), kOwn.size(), own);
        W ow;
        ow.raw(reinterpret_cast<const uint8_t*>("RTXS"), 4);
        ow.le(1, 4);
        ow.le(0, 4);
        ow.str("oom scratch build");
        ow.le(1, 4);
        ow.le(2, 4);
        ow.le(entries.size(), 4);
        ow.str("textures.bin");
        ow.le(container.size(), 8);
        ow.str("sharedassets0.assets");
        ow.str("sharedassets0.assets.resS");
        for (const Entry& e : entries) {
            ow.le(0, 4);
            ow.le(uint64_t(e.id), 8);
            ow.str(e.name);
            ow.le(e.sw, 4);
            ow.le(e.sh, 4);
            ow.le(4, 4);
            ow.le(e.mips, 4);
            ow.le(uint32_t(e.linear.size()), 4);
            ow.le(texture_subst::kStream, 1);
            ow.le(0, 1);
            ow.le(0, 2);
            ow.le(1, 4);
            ow.le(uint64_t(e.id) * 100, 8);
            ow.le(kOwn.size(), 8);
            ow.raw(own, 32);
            ow.le(e.fmt, 1);
            ow.le(e.codec, 1);
            ow.le(e.mips, 1);
            ow.le(e.layout, 1);
            ow.le(e.sw, 2);
            ow.le(e.sh, 2);
            ow.le(0, 4);
            ow.le(e.off, 8);
            ow.le(e.stored.size(), 8);
            uint8_t d[32];
            sha256(e.stored.data(), e.stored.size(), d);
            ow.raw(d, 32);
        }
        std::ofstream(oom_pack / "textures.bin", std::ios::binary)
            .write(reinterpret_cast<const char*>(container.data()), std::streamsize(container.size()));
        std::ofstream(oom_pack / "manifest.bin", std::ios::binary)
            .write(reinterpret_cast<const char*>(ow.b.data()), std::streamsize(ow.b.size()));
        uint8_t omd[32];
        sha256(ow.b.data(), ow.b.size(), omd);
        write_text(oom_data / texture_subst::kRequiredName, hex(omd, 32) + "\n");

        auto make_entry_asset = [](const Entry& e) {
            serialize::unity::Texture2D a = asset(e.id, e.name);
            a.width = e.sw;
            a.height = e.sh;
            a.mip_count = e.mips;
            a.complete_image_size = uint32_t(e.linear.size());
            return a;
        };

        expect(texture_subst::open_for_data(oom_data.generic_string(), ""), "oom/scratch pack opens");
        MockScratchDevice scratch_dev;
        render::set_device_for_test(&scratch_dev);

        // 1. Test try_drop_prefetched_for_oom(): Stored (>32 batch), Texels, Image, and Busy skip.
        {
            const uint64_t gen = serialize::prefetch::generation().load();
            // Prefetch 40 small Stored entries (IDs 1..40).
            for (int k = 1; k <= 40; k++) {
                const long idx = texture_subst::find_listed("sharedassets0.assets", k, nullptr);
                expect(idx >= 0 && texture_subst::prefetch_stored(idx, gen), "prefetch small stored entry");
            }
            // Mark entry 1 as Busy (simulating worker thread inside stage_held).
            const long busy_idx = texture_subst::find_listed("sharedassets0.assets", 1, nullptr);
            constexpr size_t kBusyReserve = 64 * 1024;
            expect(texture_subst::mark_ahead_busy_for_test(busy_idx, kBusyReserve), "mark entry 1 Busy");

            // Stage entry 50 as Kind::Texels (device_image_fn == nullptr).
            texture_subst::use_device(nullptr);
            const long lin_idx = texture_subst::find_listed("sharedassets0.assets", 50, nullptr);
            bool stage_open = true;
            expect(lin_idx >= 0 && texture_subst::prefetch_stored(lin_idx, gen, &stage_open) && stage_open,
                   "stage entry 50 as Kind::Texels");

            // Stage entry 51 as Kind::Image (MockScratchDevice::make_staged_image -> TrackedDeviceImage).
            texture_subst::use_device(&scratch_dev);
            const long swiz_idx = texture_subst::find_listed("sharedassets0.assets", 51, nullptr);
            stage_open = true;
            expect(swiz_idx >= 0 && texture_subst::prefetch_stored(swiz_idx, gen, &stage_open) && stage_open,
                   "stage entry 51 as Kind::Image");
            expect(g_live_test_images == 1, "OOM test: staged Kind::Image allocates 1 TrackedDeviceImage");

            const size_t want_stored = 39u * (8u * 8u * 4u);
            const size_t want_staged = entries[40].linear.size() + entries[41].gxm_want.size();
            expect(texture_subst::prefetched_bytes() == want_stored,
                   "OOM test: prefetched_bytes matches 39 Stored entries");
            expect(texture_subst::staged_bytes() == want_staged + kBusyReserve,
                   "OOM test: staged_bytes matches Texels + Image + Busy reservation");

            const size_t freed = texture_subst::try_drop_prefetched_for_oom();
            expect(freed == want_stored + want_staged,
                   "try_drop_prefetched_for_oom frees exact Stored + Texels + Image bytes (including >32 batch)");
            expect(texture_subst::prefetched_bytes() == 0, "try_drop_prefetched_for_oom zeroes prefetched_bytes");
            expect(texture_subst::staged_bytes() == kBusyReserve,
                   "try_drop_prefetched_for_oom preserves Busy entry's staged_bytes reservation");
            expect(g_live_test_images == 0, "try_drop_prefetched_for_oom destroys TrackedDeviceImage outside lock");
            expect(texture_subst::try_drop_prefetched_for_oom() == 0,
                   "try_drop_prefetched_for_oom returns 0 cleanly when only Busy entry remains");

            texture_subst::clear_ahead_busy_for_test(busy_idx, kBusyReserve);
            expect(texture_subst::staged_bytes() == 0 && texture_subst::prefetched_bytes() == 0,
                   "clearing Busy restores staged_bytes and prefetched_bytes to 0");
            texture_subst::use_device(nullptr);
        }

        // 2. Test low-C-heap decode scratch fallback in load_stored() + Texture2D::gpu().
        {
            static int64_t g_fake_heap_free = -1;
            auto fake_heap_probe = []() -> int64_t { return g_fake_heap_free; };
            texture_subst::set_c_heap_probe_for_test(fake_heap_probe);

            const Entry& lin_dxt5 = entries[40];   // id 50
            const Entry& swiz_dxt5 = entries[41];  // id 51
            const Entry& small_dxt5 = entries[42]; // id 52
            const Entry& lin_p8 = entries[43];     // id 53
            const Entry& raw_rgba8 = entries[44];  // id 54
            const Entry& med_dxt5 = entries[45];   // id 55 (256 KiB = 0.25 MiB)

            // 2a. Ample C-heap (64 MiB): uses normal heap decode (0 scratch calls).
            g_fake_heap_free = int64_t(64) << 20;
            {
                auto* t = new Texture2D();
                t->width = lin_dxt5.sw;
                t->height = lin_dxt5.sh;
                expect(texture_subst::load(*t, "sharedassets0.assets", lin_dxt5.id, make_entry_asset(lin_dxt5),
                                           nullptr) == Load::Loaded,
                       "high heap: linear DXT5 loads");
                expect(scratch_dev.scratch_alloc_calls == 0 && t->staged_image == nullptr && !t->staged_image_linear &&
                           t->pixels == lin_dxt5.linear,
                       "high heap: skips decode scratch and decodes into pixels");
                expect(t->gpu() != nullptr && g_live_test_images == 0, "high heap: gpu upload succeeds");
            }

            // 2b. Tight C-heap (4 MiB < texel_bytes + 8 MiB): Linear DXT5 uses scratch, uploads exact mips, frees immediately.
            g_fake_heap_free = int64_t(4) << 20;
            scratch_dev.updated_mips.clear();
            scratch_dev.update_texture_calls = 0;
            scratch_dev.upload_image_calls = 0;
            {
                auto* t = new Texture2D();
                t->width = lin_dxt5.sw;
                t->height = lin_dxt5.sh;
                expect(texture_subst::load(*t, "sharedassets0.assets", lin_dxt5.id, make_entry_asset(lin_dxt5),
                                           nullptr) == Load::Loaded,
                       "low heap linear DXT5: loads");
                expect(scratch_dev.scratch_alloc_calls == 1 && g_live_test_images == 1 && t->staged_image != nullptr &&
                           t->staged_image_linear && t->pixels.empty(),
                       "low heap linear DXT5: decodes into device scratch with empty C-heap pixels");
                expect(t->gpu() != nullptr && t->staged_image == nullptr && !t->staged_image_linear &&
                           g_live_test_images == 0,
                       "low heap linear DXT5: gpu() uploads and immediately destroys scratch buffer");
                expect(scratch_dev.upload_image_calls == 0 && int(scratch_dev.updated_mips.size()) == int(lin_dxt5.mips),
                       "low heap linear DXT5: uploads every mip via update_texture");
                std::vector<uint8_t> got;
                for (int m = 0; m < int(lin_dxt5.mips); m++) {
                    expect(scratch_dev.updated_mips[size_t(m)].first == m, "low heap linear DXT5: mip order");
                    const auto& mb = scratch_dev.updated_mips[size_t(m)].second;
                    got.insert(got.end(), mb.begin(), mb.end());
                }
                expect(got == lin_dxt5.linear, "low heap linear DXT5: uploaded bytes match exact original linear chain");
            }

            // 2c. Tight C-heap (4 MiB): GxmSwizzled DXT5 uses scratch, truncates to GXM levels, uploads via upload_device_image, frees immediately.
            scratch_dev.uploaded_images.clear();
            scratch_dev.update_texture_calls = 0;
            scratch_dev.upload_image_calls = 0;
            {
                auto* t = new Texture2D();
                t->width = swiz_dxt5.sw;
                t->height = swiz_dxt5.sh;
                expect(texture_subst::load(*t, "sharedassets0.assets", swiz_dxt5.id, make_entry_asset(swiz_dxt5),
                                           nullptr) == Load::Loaded,
                       "low heap swizzled DXT5: loads");
                expect(scratch_dev.scratch_alloc_calls == 2 && g_live_test_images == 1 && t->staged_image != nullptr &&
                           !t->staged_image_linear && t->pixels.empty() &&
                           t->staged_image->size() == swiz_dxt5.gxm_want.size(),
                       "low heap swizzled DXT5: decodes into scratch and truncates to GXM swizzled chain size");
                expect(t->gpu() != nullptr && t->staged_image == nullptr && g_live_test_images == 0,
                       "low heap swizzled DXT5: gpu() uploads and immediately destroys scratch buffer");
                expect(scratch_dev.upload_image_calls == 1 && scratch_dev.update_texture_calls == 0 &&
                           scratch_dev.uploaded_images.size() == 1 &&
                           scratch_dev.uploaded_images[0] == swiz_dxt5.gxm_want,
                       "low heap swizzled DXT5: uploads exact GXM swizzled bytes via upload_device_image");
            }

            // 2d. Proactive drop_prefetched(nullptr) when C-heap is low before large decode.
            {
                const uint64_t gen = serialize::prefetch::generation().load();
                const long small_idx = texture_subst::find_listed("sharedassets0.assets", 2, nullptr);
                expect(small_idx >= 0 && texture_subst::prefetch_stored(small_idx, gen) &&
                           texture_subst::prefetched_bytes() > 0,
                       "proactive drop setup: prefetched_bytes > 0");
                auto* t = new Texture2D();
                t->width = lin_dxt5.sw;
                t->height = lin_dxt5.sh;
                expect(texture_subst::load(*t, "sharedassets0.assets", lin_dxt5.id, make_entry_asset(lin_dxt5),
                                           nullptr) == Load::Loaded,
                       "proactive drop: large decode loads");
                expect(texture_subst::prefetched_bytes() == 0,
                       "proactive drop: stale read-ahead dropped before large low-heap decode");
                expect(t->gpu() != nullptr && g_live_test_images == 0, "proactive drop: scratch freed after gpu()");
            }

            // 2e. RADICAL_TEXTURE_DECODE_SCRATCH_ALWAYS=1 forces scratch even when c_heap_free_bytes() == -1.
            g_fake_heap_free = -1;
            radical::test::set_env("RADICAL_TEXTURE_DECODE_SCRATCH_ALWAYS", "1");
            scratch_dev.updated_mips.clear();
            {
                const int before_calls = scratch_dev.scratch_alloc_calls;
                auto* t = new Texture2D();
                t->width = small_dxt5.sw;
                t->height = small_dxt5.sh;
                expect(texture_subst::load(*t, "sharedassets0.assets", small_dxt5.id, make_entry_asset(small_dxt5),
                                           nullptr) == Load::Loaded,
                       "SCRATCH_ALWAYS=1: small LZ4 DXT5 loads");
                expect(scratch_dev.scratch_alloc_calls == before_calls + 1 && g_live_test_images == 1 &&
                           t->staged_image != nullptr && t->staged_image_linear,
                       "SCRATCH_ALWAYS=1: forces scratch allocation");
                expect(t->gpu() != nullptr && g_live_test_images == 0 && scratch_dev.updated_mips.size() == 1 &&
                           scratch_dev.updated_mips[0].second == small_dxt5.linear,
                       "SCRATCH_ALWAYS=1: uploads exact bytes and releases scratch immediately");
            }
            radical::test::set_env("RADICAL_TEXTURE_DECODE_SCRATCH_ALWAYS", "");

            // 2f. Scratch allocation returns nullptr (CDRAM low): tries combined block then texel-only
            //     dual-block, marks texel scratch tried, and falls back cleanly to normal heap decode.
            g_fake_heap_free = int64_t(4) << 20;
            scratch_dev.fail_scratch = true;
            scratch_dev.updated_mips.clear();
            {
                const int before_calls = scratch_dev.scratch_alloc_calls;
                auto* t = new Texture2D();
                t->width = lin_dxt5.sw;
                t->height = lin_dxt5.sh;
                expect(texture_subst::load(*t, "sharedassets0.assets", lin_dxt5.id, make_entry_asset(lin_dxt5),
                                           nullptr) == Load::Loaded,
                       "scratch fallback: loads via C-heap when alloc_texture_decode_scratch returns nullptr");
                expect(scratch_dev.scratch_alloc_calls == before_calls + 2 && t->staged_image == nullptr &&
                           t->pixels == lin_dxt5.linear && g_live_test_images == 0,
                       "scratch fallback: tries combined then texel scratch, then falls back cleanly to heap pixels");
                expect(t->gpu() != nullptr, "scratch fallback: gpu upload succeeds");
            }
            scratch_dev.fail_scratch = false;

            // 2g. Paletted P8 under low C-heap: skips scratch when CPU expansion needed, uses scratch when supported.
            scratch_dev.support_paletted = false;
            scratch_dev.updated_mips.clear();
            {
                const int before_calls = scratch_dev.scratch_alloc_calls;
                auto* t = new Texture2D();
                t->width = lin_p8.sw;
                t->height = lin_p8.sh;
                expect(texture_subst::load(*t, "sharedassets0.assets", lin_p8.id, make_entry_asset(lin_p8), nullptr) ==
                           Load::Loaded,
                       "low heap P8 unsupported: loads");
                expect(scratch_dev.scratch_alloc_calls == before_calls && t->staged_image == nullptr &&
                           t->pixel_format == gfx::Format::RGBA8 && t->pixels == p8_want_rgba,
                       "low heap P8 unsupported: skips scratch and expands to RGBA8 on CPU");
                expect(t->gpu() != nullptr && g_live_test_images == 0, "low heap P8 unsupported: gpu upload succeeds");
            }
            scratch_dev.support_paletted = true;
            scratch_dev.updated_mips.clear();
            {
                const int before_calls = scratch_dev.scratch_alloc_calls;
                auto* t = new Texture2D();
                t->width = lin_p8.sw;
                t->height = lin_p8.sh;
                expect(texture_subst::load(*t, "sharedassets0.assets", lin_p8.id, make_entry_asset(lin_p8), nullptr) ==
                           Load::Loaded,
                       "low heap P8 supported: loads");
                expect(scratch_dev.scratch_alloc_calls == before_calls + 1 && g_live_test_images == 1 &&
                           t->staged_image != nullptr && t->staged_image_linear && t->pixel_format == gfx::Format::P8,
                       "low heap P8 supported: decodes raw P8 into scratch");
                expect(t->gpu() != nullptr && g_live_test_images == 0 && scratch_dev.updated_mips.size() == 1 &&
                           scratch_dev.updated_mips[0].second == lin_p8.linear,
                       "low heap P8 supported: uploads exact P8 payload and frees scratch immediately");
            }

            // 2h. Single-block [decoded|stored] LZ4 & raw (kCodecNone) zero-C-heap paths, SHA-256 verify, and NoMemory retry.
            {
                // Verify LZ4 low-heap allocates a single [decoded|stored] block and survives injected read_at alloc failure.
                g_fake_heap_free = int64_t(4) << 20;
                scratch_dev.updated_mips.clear();
                scratch_dev.scratch_alloc_sizes.clear();
                texture_pack::inject_read_alloc_failures(1);
                {
                    auto* t = new Texture2D();
                    t->width = lin_dxt5.sw;
                    t->height = lin_dxt5.sh;
                    expect(texture_subst::load(*t, "sharedassets0.assets", lin_dxt5.id, make_entry_asset(lin_dxt5),
                                               nullptr) == Load::Loaded,
                           "single-block LZ4: loads under low heap even with read_at alloc failure injected");
                    expect(scratch_dev.scratch_alloc_sizes.size() == 1 &&
                               scratch_dev.scratch_alloc_sizes[0] == lin_dxt5.linear.size() + lin_dxt5.stored.size(),
                           "single-block LZ4: allocates single [decoded|stored] scratch block");
                    expect(t->gpu() != nullptr && g_live_test_images == 0,
                           "single-block LZ4: gpu upload succeeds and releases scratch");
                }
                texture_pack::inject_read_alloc_failures(0);

                // Verify raw (kCodecNone) low-heap allocates single texel_bytes scratch block and bypasses read_at.
                scratch_dev.updated_mips.clear();
                scratch_dev.scratch_alloc_sizes.clear();
                texture_pack::inject_read_alloc_failures(1);
                {
                    auto* t = new Texture2D();
                    t->width = raw_rgba8.sw;
                    t->height = raw_rgba8.sh;
                    expect(texture_subst::load(*t, "sharedassets0.assets", raw_rgba8.id, make_entry_asset(raw_rgba8),
                                               nullptr) == Load::Loaded,
                           "single-block raw: loads under low heap with read_at alloc failure injected");
                    expect(scratch_dev.scratch_alloc_sizes.size() == 1 &&
                               scratch_dev.scratch_alloc_sizes[0] == raw_rgba8.linear.size() &&
                               t->staged_image != nullptr && t->staged_image_linear && t->pixels.empty(),
                           "single-block raw: allocates single scratch block of texel_bytes");
                    expect(t->gpu() != nullptr && g_live_test_images == 0 && scratch_dev.updated_mips.size() == 1 &&
                               scratch_dev.updated_mips[0].second == raw_rgba8.linear,
                           "single-block raw: uploads exact pixels and frees scratch immediately");
                }
                texture_pack::inject_read_alloc_failures(0);

                // Verify ReadResult::NoMemory retry under HIGH C-heap (race) drops read-ahead and retries via single-block scratch.
                g_fake_heap_free = int64_t(64) << 20;
                scratch_dev.updated_mips.clear();
                scratch_dev.scratch_alloc_sizes.clear();
                {
                    const uint64_t gen = serialize::prefetch::generation().load();
                    const long small_idx = texture_subst::find_listed("sharedassets0.assets", 2, nullptr);
                    expect(small_idx >= 0 && texture_subst::prefetch_stored(small_idx, gen) &&
                               texture_subst::prefetched_bytes() > 0,
                           "NoMemory retry setup: prefetched_bytes > 0");
                    texture_pack::inject_read_alloc_failures(1);
                    auto* t = new Texture2D();
                    t->width = lin_dxt5.sw;
                    t->height = lin_dxt5.sh;
                    expect(texture_subst::load(*t, "sharedassets0.assets", lin_dxt5.id, make_entry_asset(lin_dxt5),
                                               nullptr) == Load::Loaded,
                           "NoMemory retry: recovers via single-block device scratch when read_at returns NoMemory");
                    expect(texture_subst::prefetched_bytes() == 0 && scratch_dev.scratch_alloc_sizes.size() == 1 &&
                               scratch_dev.scratch_alloc_sizes[0] == lin_dxt5.linear.size() + lin_dxt5.stored.size(),
                           "NoMemory retry: drops prefetched and allocates [decoded|stored] scratch");
                    expect(t->gpu() != nullptr && g_live_test_images == 0,
                           "NoMemory retry: gpu upload succeeds and releases scratch");
                    std::vector<uint8_t> got;
                    for (int m = 0; m < int(lin_dxt5.mips); m++) {
                        const auto& mb = scratch_dev.updated_mips[size_t(m)].second;
                        got.insert(got.end(), mb.begin(), mb.end());
                    }
                    expect(got == lin_dxt5.linear, "NoMemory retry: decoded pixels are byte-identical");
                }

                // Verify SequentialReadScope is bypassed on low-heap single-block scratch loads.
                g_fake_heap_free = int64_t(4) << 20;
                scratch_dev.scratch_alloc_sizes.clear();
                {
                    std::vector<texture_subst::ReadSpan> spans = {
                        {0, lin_dxt5.off, lin_dxt5.stored.size()},
                        {0, swiz_dxt5.off, swiz_dxt5.stored.size()},
                    };
                    texture_subst::SequentialReadScope scope(std::move(spans));
                    texture_pack::inject_read_alloc_failures(2);
                    auto* t = new Texture2D();
                    t->width = lin_dxt5.sw;
                    t->height = lin_dxt5.sh;
                    expect(texture_subst::load(*t, "sharedassets0.assets", lin_dxt5.id, make_entry_asset(lin_dxt5),
                                               nullptr) == Load::Loaded &&
                               scratch_dev.scratch_alloc_sizes.size() == 1,
                           "low-heap single-block scratch bypasses SequentialReadScope C-heap coalescing");
                    expect(t->gpu() != nullptr && g_live_test_images == 0, "low-heap seq bypass: uploads cleanly");
                    texture_pack::inject_read_alloc_failures(0);
                }

                // Verify SHA-256 verification on single-block LZ4 tail and raw scratch paths + corruption rejection.
                radical::test::set_env("RADICAL_TEXTURE_SUBST_VERIFY", "1");
                expect(texture_subst::open_for_data(oom_data.generic_string(), ""),
                       "oom/scratch pack reopens with VERIFY=1");
                g_fake_heap_free = int64_t(4) << 20;
                {
                    auto* t1 = new Texture2D();
                    t1->width = lin_dxt5.sw;
                    t1->height = lin_dxt5.sh;
                    expect(texture_subst::load(*t1, "sharedassets0.assets", lin_dxt5.id, make_entry_asset(lin_dxt5),
                                               nullptr) == Load::Loaded &&
                               texture_subst::stored_hashes_for_test() == 1,
                           "single-block LZ4 + VERIFY=1 verifies stored tail SHA-256");
                    expect(t1->gpu() != nullptr && g_live_test_images == 0, "single-block LZ4 + VERIFY=1 uploads");

                    auto* t2 = new Texture2D();
                    t2->width = raw_rgba8.sw;
                    t2->height = raw_rgba8.sh;
                    expect(texture_subst::load(*t2, "sharedassets0.assets", raw_rgba8.id, make_entry_asset(raw_rgba8),
                                               nullptr) == Load::Loaded &&
                               texture_subst::stored_hashes_for_test() == 2,
                           "single-block raw + VERIFY=1 verifies stored SHA-256");
                    expect(t2->gpu() != nullptr && g_live_test_images == 0, "single-block raw + VERIFY=1 uploads");
                }
                texture_subst::close();

                // Corrupt 1 byte in lin_dxt5's stored bytes and verify single-block path rejects it with Load::Failed.
                const fs::path oom_bin = oom_pack / "textures.bin";
                std::vector<uint8_t> bad_container = container;
                bad_container[size_t(lin_dxt5.off)] ^= 0xFF;
                std::ofstream(oom_bin, std::ios::binary)
                    .write(reinterpret_cast<const char*>(bad_container.data()), std::streamsize(bad_container.size()));
                expect(texture_subst::open_for_data(oom_data.generic_string(), ""),
                       "corrupted oom/scratch pack opens with VERIFY=1");
                {
                    auto* t = new Texture2D();
                    t->width = lin_dxt5.sw;
                    t->height = lin_dxt5.sh;
                    expect(texture_subst::load(*t, "sharedassets0.assets", lin_dxt5.id, make_entry_asset(lin_dxt5),
                                               nullptr) == Load::Failed &&
                               g_live_test_images == 0,
                           "single-block LZ4 + VERIFY=1 rejects corrupted tail SHA-256 and frees scratch");
                }
                texture_subst::close();
                std::ofstream(oom_bin, std::ios::binary)
                    .write(reinterpret_cast<const char*>(container.data()), std::streamsize(container.size()));
                radical::test::set_env("RADICAL_TEXTURE_SUBST_VERIFY", "");
                expect(texture_subst::open_for_data(oom_data.generic_string(), ""),
                       "restored oom/scratch pack reopens");
            }

            // 2i. 256 KiB (0.25 MiB) LZ4 low-heap path + dual-block CDRAM scratch fallback (success, NoMemory,
            //     SHA-256 verify/corrupt, LZ4 corrupt, and single-scratch-slot non-poisoning fallback).
            {
                // 256 KiB (0.25 MiB) LZ4 texture under free_heap == 0 uses device scratch directly (zero C-heap).
                g_fake_heap_free = 0;
                scratch_dev.updated_mips.clear();
                scratch_dev.scratch_alloc_sizes.clear();
                texture_pack::inject_read_alloc_failures(1);
                {
                    auto* t = new Texture2D();
                    t->width = med_dxt5.sw;
                    t->height = med_dxt5.sh;
                    expect(texture_subst::load(*t, "sharedassets0.assets", med_dxt5.id, make_entry_asset(med_dxt5),
                                               nullptr) == Load::Loaded,
                           "256 KiB LZ4 free_heap=0: loads via device scratch without touching C-heap");
                    expect(scratch_dev.scratch_alloc_sizes.size() == 1 &&
                               scratch_dev.scratch_alloc_sizes[0] == med_dxt5.linear.size() + med_dxt5.stored.size() &&
                               t->staged_image != nullptr && t->pixels.empty() && g_live_test_images == 1,
                           "256 KiB LZ4 free_heap=0: allocates device scratch and keeps C-heap pixels empty");
                    expect(t->gpu() != nullptr && g_live_test_images == 0 && scratch_dev.updated_mips.size() == 1 &&
                               scratch_dev.updated_mips[0].second == med_dxt5.linear,
                           "256 KiB LZ4 free_heap=0: uploads exact pixels and frees scratch immediately");
                }
                texture_pack::inject_read_alloc_failures(0);

                // Dual-block CDRAM scratch fallback when single combined [decoded|stored] block doesn't fit
                // (simulated by capping max_single_scratch_bytes to lin_dxt5.linear.size()).
                scratch_dev.max_single_scratch_bytes = lin_dxt5.linear.size();
                g_fake_heap_free = 0;
                scratch_dev.updated_mips.clear();
                scratch_dev.scratch_alloc_sizes.clear();
                texture_pack::inject_read_alloc_failures(1);
                {
                    auto* t = new Texture2D();
                    t->width = lin_dxt5.sw;
                    t->height = lin_dxt5.sh;
                    expect(texture_subst::load(*t, "sharedassets0.assets", lin_dxt5.id, make_entry_asset(lin_dxt5),
                                               nullptr) == Load::Loaded,
                           "dual-block LZ4 low-heap: recovers when combined scratch exceeds single-block cap");
                    expect(scratch_dev.scratch_alloc_sizes.size() == 3 &&
                               scratch_dev.scratch_alloc_sizes[0] == lin_dxt5.linear.size() + lin_dxt5.stored.size() &&
                               scratch_dev.scratch_alloc_sizes[1] == lin_dxt5.linear.size() &&
                               scratch_dev.scratch_alloc_sizes[2] == lin_dxt5.stored.size() &&
                               g_live_test_images == 1 && t->staged_image != nullptr && t->pixels.empty(),
                           "dual-block LZ4 low-heap: allocates dst+src separately and frees src immediately after decode");
                    expect(t->gpu() != nullptr && g_live_test_images == 0,
                           "dual-block LZ4 low-heap: uploads cleanly and releases destination scratch");
                    std::vector<uint8_t> got;
                    for (int m = 0; m < int(lin_dxt5.mips); m++) {
                        const auto& mb = scratch_dev.updated_mips[size_t(m)].second;
                        got.insert(got.end(), mb.begin(), mb.end());
                    }
                    expect(got == lin_dxt5.linear, "dual-block LZ4 low-heap: decoded pixels are byte-identical");
                }
                texture_pack::inject_read_alloc_failures(0);

                // Dual-block CDRAM scratch fallback on ReadResult::NoMemory under high C-heap.
                g_fake_heap_free = int64_t(64) << 20;
                scratch_dev.updated_mips.clear();
                scratch_dev.scratch_alloc_sizes.clear();
                texture_pack::inject_read_alloc_failures(1);
                {
                    auto* t = new Texture2D();
                    t->width = lin_dxt5.sw;
                    t->height = lin_dxt5.sh;
                    expect(texture_subst::load(*t, "sharedassets0.assets", lin_dxt5.id, make_entry_asset(lin_dxt5),
                                               nullptr) == Load::Loaded &&
                               scratch_dev.scratch_alloc_sizes.size() == 3 && g_live_test_images == 1,
                           "dual-block LZ4 NoMemory: recovers cleanly via two-block scratch");
                    expect(t->gpu() != nullptr && g_live_test_images == 0,
                           "dual-block LZ4 NoMemory: uploads and frees scratch");
                }
                texture_pack::inject_read_alloc_failures(0);

                // Dual-block CDRAM scratch + VERIFY=1: passes valid bytes and rejects 1-byte corruption with 0 leaks.
                const fs::path oom_bin = oom_pack / "textures.bin";
                radical::test::set_env("RADICAL_TEXTURE_SUBST_VERIFY", "1");
                expect(texture_subst::open_for_data(oom_data.generic_string(), ""),
                       "dual-block VERIFY=1: pack reopens");
                g_fake_heap_free = 0;
                {
                    auto* t = new Texture2D();
                    t->width = lin_dxt5.sw;
                    t->height = lin_dxt5.sh;
                    expect(texture_subst::load(*t, "sharedassets0.assets", lin_dxt5.id, make_entry_asset(lin_dxt5),
                                               nullptr) == Load::Loaded &&
                               texture_subst::stored_hashes_for_test() == 1 && g_live_test_images == 1,
                           "dual-block VERIFY=1: verifies SHA-256 of stored scratch buffer");
                    expect(t->gpu() != nullptr && g_live_test_images == 0, "dual-block VERIFY=1: uploads cleanly");
                }
                texture_subst::close();

                std::vector<uint8_t> bad_container = container;
                bad_container[size_t(lin_dxt5.off)] ^= 0xFF;
                std::ofstream(oom_bin, std::ios::binary)
                    .write(reinterpret_cast<const char*>(bad_container.data()), std::streamsize(bad_container.size()));
                expect(texture_subst::open_for_data(oom_data.generic_string(), ""),
                       "dual-block corrupt VERIFY=1: pack opens");
                {
                    auto* t = new Texture2D();
                    t->width = lin_dxt5.sw;
                    t->height = lin_dxt5.sh;
                    expect(texture_subst::load(*t, "sharedassets0.assets", lin_dxt5.id, make_entry_asset(lin_dxt5),
                                               nullptr) == Load::Failed &&
                               g_live_test_images == 0,
                           "dual-block VERIFY=1: rejects corrupted stored bytes and frees both scratch blocks");
                }
                texture_subst::close();

                // Corrupt LZ4 stream with VERIFY=0 (triggers LZ4_decompress_safe error in dual-block path).
                radical::test::set_env("RADICAL_TEXTURE_SUBST_VERIFY", "");
                std::fill(bad_container.begin() + ptrdiff_t(lin_dxt5.off),
                          bad_container.begin() + ptrdiff_t(lin_dxt5.off + lin_dxt5.stored.size()), uint8_t(0xFF));
                std::ofstream(oom_bin, std::ios::binary)
                    .write(reinterpret_cast<const char*>(bad_container.data()), std::streamsize(bad_container.size()));
                expect(texture_subst::open_for_data(oom_data.generic_string(), ""),
                       "dual-block corrupt LZ4: pack opens");
                {
                    auto* t = new Texture2D();
                    t->width = lin_dxt5.sw;
                    t->height = lin_dxt5.sh;
                    expect(texture_subst::load(*t, "sharedassets0.assets", lin_dxt5.id, make_entry_asset(lin_dxt5),
                                               nullptr) == Load::Failed &&
                               g_live_test_images == 0,
                           "dual-block corrupt LZ4: rejects invalid LZ4 payload and frees both scratch blocks");
                }
                texture_subst::close();
                std::ofstream(oom_bin, std::ios::binary)
                    .write(reinterpret_cast<const char*>(container.data()), std::streamsize(container.size()));
                expect(texture_subst::open_for_data(oom_data.generic_string(), ""),
                       "dual-block tests: restored pack reopens");

                // Single simultaneous scratch slot: combined fails (> cap) and dual-block src fails (max_simultaneous == 1),
                // but tried_texel_scratch_alloc stays false so after read_stored_bytes succeeds on C-heap, destination
                // still decodes into device scratch instead of allocating texel_bytes on C-heap!
                scratch_dev.max_simultaneous_scratch_blocks = 1;
                scratch_dev.scratch_alloc_sizes.clear();
                scratch_dev.updated_mips.clear();
                g_fake_heap_free = 0;
                {
                    auto* t = new Texture2D();
                    t->width = lin_dxt5.sw;
                    t->height = lin_dxt5.sh;
                    expect(texture_subst::load(*t, "sharedassets0.assets", lin_dxt5.id, make_entry_asset(lin_dxt5),
                                               nullptr) == Load::Loaded &&
                               t->staged_image != nullptr && t->pixels.empty() && g_live_test_images == 1,
                           "single-slot scratch fallback: still uses texel device scratch after dual-block src fails");
                    expect(t->gpu() != nullptr && g_live_test_images == 0,
                           "single-slot scratch fallback: uploads cleanly and frees scratch");
                }
                scratch_dev.max_single_scratch_bytes = SIZE_MAX;
                scratch_dev.max_simultaneous_scratch_blocks = INT_MAX;
            }

            texture_subst::set_c_heap_probe_for_test(nullptr);
        }

        render::set_device_for_test(nullptr);
        texture_subst::close();
    }

    // PackFolder::read_into unit tests: valid reads, multi-chunk (>128 KiB) with ReadGate/ReadTimes, 0-byte reads,
    // null dst, invalid container, out-of-bounds/overflow, and immunity to injected alloc failures.
    {
        const fs::path pf_dir = root / "PackFolderReadInto";
        fs::create_directories(pf_dir);
        constexpr size_t kContSize = 300 * 1024 + 17;  // > 2 * kReadChunk (128 KiB)
        std::vector<uint8_t> data_bytes(kContSize);
        for (size_t i = 0; i < kContSize; ++i) data_bytes[i] = uint8_t((i * 131u + 7u) & 0xFFu);
        std::ofstream(pf_dir / "c0.bin", std::ios::binary)
            .write(reinterpret_cast<const char*>(data_bytes.data()), std::streamsize(data_bytes.size()));

        texture_pack::PackFolder folder;
        std::string why;
        expect(folder.open(pf_dir.generic_string(), why), "read_into: PackFolder opens");
        const int cid = folder.open_container("c0.bin", data_bytes.size(), why);
        expect(cid == 0, "read_into: container opens");

        // Multi-chunk read with gate & timing.
        struct CountGate final : public texture_pack::ReadGate {
            mutable int enters = 0, leaves = 0;
            void enter() const override { enters++; }
            void leave() const override { leaves++; }
        } gate;
        texture_pack::ReadTimes times;
        const uint64_t off = 1023;
        const size_t len = 260 * 1024;
        std::vector<uint8_t> dst(len + 16, 0xCC);
        texture_pack::inject_read_alloc_failures(1);
        const auto rr = folder.read_into(cid, off, len, dst.data(), why, &gate, &times);
        expect(rr == texture_pack::ReadResult::Ok &&
                   std::memcmp(dst.data(), data_bytes.data() + off, len) == 0 &&
                   std::all_of(dst.begin() + ptrdiff_t(len), dst.end(), [](uint8_t b) { return b == 0xCC; }) &&
                   gate.enters >= 3 && gate.enters == gate.leaves && times.read >= 0.0,
               "read_into: multi-chunk read succeeds with gate/times and ignores injected alloc failures");
        // Confirm injected alloc failure was NOT consumed by read_into (still triggers on read_at).
        std::vector<uint8_t> tmp_at;
        expect(folder.read_at(cid, 0, 16, tmp_at, why) == texture_pack::ReadResult::NoMemory,
               "read_into: zero heap allocation leaves injected read_at failure untouched");

        // 0-byte reads (including at exact EOF and with dst == nullptr).
        expect(folder.read_into(cid, 0, 0, nullptr, why) == texture_pack::ReadResult::Ok &&
                   folder.read_into(cid, data_bytes.size(), 0, nullptr, why) == texture_pack::ReadResult::Ok,
               "read_into: 0-byte read at 0 and EOF succeeds even with dst == nullptr");

        // Rejections: null dst with bytes > 0, bad container, past EOF, overflow.
        expect(folder.read_into(cid, 0, 1, nullptr, why) == texture_pack::ReadResult::Invalid,
               "read_into: rejects null dst when bytes > 0");
        expect(folder.read_into(-1, 0, 1, dst.data(), why) == texture_pack::ReadResult::Invalid &&
                   folder.read_into(1, 0, 1, dst.data(), why) == texture_pack::ReadResult::Invalid,
               "read_into: rejects invalid container index");
        expect(folder.read_into(cid, data_bytes.size() + 1, 0, nullptr, why) == texture_pack::ReadResult::Invalid &&
                   folder.read_into(cid, data_bytes.size() - 4, 5, dst.data(), why) ==
                       texture_pack::ReadResult::Invalid &&
                   folder.read_into(cid, UINT64_MAX - 2, 10, dst.data(), why) == texture_pack::ReadResult::Invalid &&
                   folder.read_into(cid, 0, UINT64_MAX, dst.data(), why) == texture_pack::ReadResult::Invalid,
               "read_into: rejects out-of-bounds and overflowing ranges");
        folder.close();
    }

    // Texture2D::stream_upload tests:
    //  1. Un-packed native Texture2D uses device scratch via fmt::decode_mip_stream_into (RGBA32 + RGB24 expand)
    //     under low C-heap and RADICAL_TEXTURE_DECODE_SCRATCH_ALWAYS=1, releasing scratch immediately.
    //  2. Listed & matched Texture2D in a substitution pack does NOT fall back to uncompressed BC7 decode on
    //     texture_subst::Load::Failed (both via load_bound_header and via texture_subst::load), throttles retry on
    //     the same frame, recovers on the next frame, while Load::Mismatch still falls back to the asset's own data.
    {
        auto push_be32 = [](std::vector<uint8_t>& v, uint32_t x) {
            v.push_back(uint8_t(x >> 24));
            v.push_back(uint8_t(x >> 16));
            v.push_back(uint8_t(x >> 8));
            v.push_back(uint8_t(x));
        };
        auto push_le16 = [](std::vector<uint8_t>& v, uint16_t x) {
            v.push_back(uint8_t(x));
            v.push_back(uint8_t(x >> 8));
        };
        auto push_le32 = [](std::vector<uint8_t>& v, uint32_t x) {
            v.push_back(uint8_t(x));
            v.push_back(uint8_t(x >> 8));
            v.push_back(uint8_t(x >> 16));
            v.push_back(uint8_t(x >> 24));
        };
        auto push_le64 = [&](std::vector<uint8_t>& v, uint64_t x) {
            push_le32(v, uint32_t(x));
            push_le32(v, uint32_t(x >> 32));
        };
        auto push_rtts_str = [&](std::vector<uint8_t>& v, const std::string& s) {
            push_le32(v, uint32_t(s.size()));
            v.insert(v.end(), s.begin(), s.end());
        };
        auto push_unity_str = [&](std::vector<uint8_t>& v, const std::string& s) {
            push_le32(v, uint32_t(s.size()));
            v.insert(v.end(), s.begin(), s.end());
            while (v.size() % 4) v.push_back(0);
        };

        struct NodeSpec {
            uint8_t level;
            const char* type;
            const char* name;
            int32_t byte_size;
            uint32_t meta_flag;
        };
        const std::vector<NodeSpec> bs_nodes = {
            {0, "BuildSettings", "Base", -1, 0},
            {1, "vector", "scenes", -1, 0},
            {2, "Array", "Array", -1, 0},
            {3, "int", "size", 4, 0},
            {3, "string", "data", -1, 0},
            {4, "Array", "Array", -1, 0x4000},
            {5, "int", "size", 4, 0},
            {5, "char", "data", 1, 0},
        };
        const std::vector<NodeSpec> tex_nodes = {
            {0, "Texture2D", "Base", -1, 0},
            {1, "string", "m_Name", -1, 0x8000},
            {2, "Array", "Array", -1, 0x4001},
            {3, "int", "size", 4, 1},
            {3, "char", "data", 1, 1},
            {1, "int", "m_Width", 4, 0},
            {1, "int", "m_Height", 4, 0},
            {1, "unsigned int", "m_CompleteImageSize", 4, 0},
            {1, "int", "m_TextureFormat", 4, 0},
            {1, "int", "m_MipCount", 4, 0},
            {1, "bool", "m_IsReadable", 1, 0x4000},
            {1, "int", "m_ImageCount", 4, 0},
            {1, "int", "m_TextureDimension", 4, 0},
            {1, "GLTextureSettings", "m_TextureSettings", -1, 0},
            {2, "int", "m_FilterMode", 4, 0},
            {2, "int", "m_Aniso", 4, 0},
            {2, "float", "m_MipBias", 4, 0},
            {2, "int", "m_WrapU", 4, 0},
            {2, "int", "m_WrapV", 4, 0},
            {1, "TypelessData", "image data", -1, 0x4000},
            {2, "int", "size", 4, 0},
            {2, "UInt8", "data", 1, 0},
            {1, "StreamingInfo", "m_StreamData", -1, 0},
            {2, "UInt64", "offset", 8, 0},
            {2, "unsigned int", "size", 4, 0},
            {2, "string", "path", -1, 0x8000},
            {3, "Array", "Array", -1, 0x4001},
            {4, "int", "size", 4, 1},
            {4, "char", "data", 1, 1},
        };
        std::vector<std::string> strs = {""};
        auto sid = [&](const std::string& s) -> uint32_t {
            for (size_t i = 0; i < strs.size(); ++i)
                if (strs[i] == s) return uint32_t(i);
            strs.push_back(s);
            return uint32_t(strs.size() - 1);
        };
        sid("Texture2D");
        sid("BuildSettings");
        for (const auto& n : tex_nodes) {
            sid(n.type);
            sid(n.name);
        }
        for (const auto& n : bs_nodes) {
            sid(n.type);
            sid(n.name);
        }
        std::vector<uint8_t> schema_bytes;
        schema_bytes.insert(schema_bytes.end(), {'R', 'T', 'T', 'S'});
        push_le32(schema_bytes, 1);
        push_rtts_str(schema_bytes, "6000.0.60f1");
        push_rtts_str(schema_bytes, "scratch upload test schema");
        push_le32(schema_bytes, uint32_t(strs.size()));
        for (const auto& s : strs) push_rtts_str(schema_bytes, s);
        push_le32(schema_bytes, 0);
        push_le32(schema_bytes, 2);
        auto emit_class = [&](int32_t cid, const char* cname, const std::vector<NodeSpec>& nodes) {
            push_le32(schema_bytes, uint32_t(cid));
            push_le32(schema_bytes, sid(cname));
            push_le32(schema_bytes, sid(""));
            push_le32(schema_bytes, 0);
            push_le64(schema_bytes, 0);
            push_le32(schema_bytes, uint32_t(nodes.size()));
            for (const auto& n : nodes) {
                schema_bytes.push_back(n.level);
                schema_bytes.push_back(0);
                push_le16(schema_bytes, 1);
                push_le32(schema_bytes, sid(n.type));
                push_le32(schema_bytes, sid(n.name));
                push_le32(schema_bytes, uint32_t(n.byte_size));
                push_le32(schema_bytes, n.meta_flag);
            }
        };
        emit_class(28, "Texture2D", tex_nodes);
        emit_class(141, "BuildSettings", bs_nodes);

        auto make_tex_obj = [&](const std::string& name, int tw, int th, int32_t tf, int mips,
                                const std::string& spath, uint64_t soff, uint32_t ssz) {
            std::vector<uint8_t> b;
            push_unity_str(b, name);
            push_le32(b, uint32_t(tw));
            push_le32(b, uint32_t(th));
            push_le32(b, ssz);
            push_le32(b, uint32_t(tf));
            push_le32(b, uint32_t(mips));
            b.push_back(0);  // is_readable = false
            while (b.size() % 4) b.push_back(0);
            push_le32(b, 1);
            push_le32(b, 2);
            push_le32(b, 1);
            push_le32(b, 1);
            push_le32(b, 0);
            push_le32(b, 1);
            push_le32(b, 1);
            push_le32(b, 0);  // empty inline image data
            push_le64(b, soff);
            push_le32(b, ssz);
            push_unity_str(b, spath);
            return b;
        };

        // Stream blob contents:
        //   - path_id 101: native 512x256 RGBA32 (512 KiB)
        //   - path_id 102: native 512x256 RGB24 (384 KiB src -> 512 KiB expanded RGBA8)
        //   - path_id 103: BC7 16x16 (256 bytes, listed in bound subst pack; device reports BC7 unsupported)
        //   - path_id 104: BC7 16x16 (256 bytes, listed in unbound subst pack with mismatched source bytes)
        std::vector<uint8_t> rgba_src(512u * 256u * 4u);
        for (size_t i = 0; i < rgba_src.size(); ++i) rgba_src[i] = uint8_t((i * 17u + 3u) & 0xFFu);
        std::vector<uint8_t> rgb24_src(512u * 256u * 3u);
        std::vector<uint8_t> rgb24_want(512u * 256u * 4u);
        for (size_t p = 0; p < 512u * 256u; ++p) {
            rgb24_src[p * 3 + 0] = uint8_t((p * 7u + 1u) & 0xFFu);
            rgb24_src[p * 3 + 1] = uint8_t((p * 13u + 2u) & 0xFFu);
            rgb24_src[p * 3 + 2] = uint8_t((p * 29u + 5u) & 0xFFu);
            rgb24_want[p * 4 + 0] = rgb24_src[p * 3 + 0];
            rgb24_want[p * 4 + 1] = rgb24_src[p * 3 + 1];
            rgb24_want[p * 4 + 2] = rgb24_src[p * 3 + 2];
            rgb24_want[p * 4 + 3] = 255;
        }
        // Valid 16x16 BC7 blocks (16 blocks * 16 bytes = 256 bytes): mode 6 solid colour blocks.
        std::vector<uint8_t> bc7_src(16u * 16u, 0);
        for (size_t blk = 0; blk < 16; ++blk) bc7_src[blk * 16] = 0x40;

        std::vector<uint8_t> res_s;
        const uint64_t off_101 = res_s.size();
        res_s.insert(res_s.end(), rgba_src.begin(), rgba_src.end());
        const uint64_t off_102 = res_s.size();
        res_s.insert(res_s.end(), rgb24_src.begin(), rgb24_src.end());
        const uint64_t off_103 = res_s.size();
        res_s.insert(res_s.end(), bc7_src.begin(), bc7_src.end());
        const uint64_t off_104 = res_s.size();
        res_s.insert(res_s.end(), bc7_src.begin(), bc7_src.end());

        struct ObjSpec {
            int64_t path_id;
            int32_t class_id;
            std::vector<uint8_t> payload;
        };
        auto build_sf = [&](const std::vector<ObjSpec>& list) {
            std::vector<uint8_t> meta;
            const char* ver = "6000.0.60f1";
            meta.insert(meta.end(), ver, ver + std::strlen(ver) + 1);
            push_le32(meta, 5);
            meta.push_back(0);
            push_le32(meta, uint32_t(list.size()));
            for (const auto& o : list) {
                push_le32(meta, uint32_t(o.class_id));
                meta.push_back(0);
                meta.push_back(0xFF);
                meta.push_back(0xFF);
                for (int k = 0; k < 16; ++k) meta.push_back(0);
            }
            push_le32(meta, uint32_t(list.size()));
            while (meta.size() % 4) meta.push_back(0);
            uint32_t rel_off = 0;
            std::vector<uint8_t> payload_blob;
            for (size_t i = 0; i < list.size(); ++i) {
                push_le64(meta, uint64_t(list[i].path_id));
                push_le32(meta, rel_off);
                push_le32(meta, uint32_t(list[i].payload.size()));
                push_le32(meta, uint32_t(i));
                payload_blob.insert(payload_blob.end(), list[i].payload.begin(), list[i].payload.end());
                rel_off += uint32_t(list[i].payload.size());
            }
            push_le32(meta, 0);
            push_le32(meta, 0);
            meta.push_back(0);
            const uint32_t data_offset = (20u + uint32_t(meta.size()) + 15u) & ~15u;
            const uint32_t file_size = data_offset + uint32_t(payload_blob.size());
            std::vector<uint8_t> out;
            push_be32(out, uint32_t(meta.size()));
            push_be32(out, file_size);
            push_be32(out, 17);
            push_be32(out, data_offset);
            for (int k = 0; k < 4; ++k) out.push_back(0);
            out.insert(out.end(), meta.begin(), meta.end());
            out.resize(data_offset, 0);
            out.insert(out.end(), payload_blob.begin(), payload_blob.end());
            return out;
        };

        std::vector<uint8_t> bs_payload;
        push_le32(bs_payload, 1);
        push_unity_str(bs_payload, "Assets/Scene0.unity");
        const std::vector<uint8_t> ggm_bytes = build_sf({{1, 141, bs_payload}});
        const std::vector<uint8_t> sf_bytes = build_sf({
            {101, 28, make_tex_obj("native_rgba32", 512, 256, fmt::tex::RGBA32, 1, "sharedassets0.assets.resS", off_101,
                                   uint32_t(rgba_src.size()))},
            {102, 28, make_tex_obj("native_rgb24", 512, 256, fmt::tex::RGB24, 1, "sharedassets0.assets.resS", off_102,
                                   uint32_t(rgb24_src.size()))},
            {103, 28, make_tex_obj("packed_bc7", 16, 16, fmt::tex::BC7, 1, "sharedassets0.assets.resS", off_103,
                                   uint32_t(bc7_src.size()))},
            {104, 28, make_tex_obj("mismatch_bc7", 16, 16, fmt::tex::BC7, 1, "sharedassets0.assets.resS", off_104,
                                   uint32_t(bc7_src.size()))},
        });

        const fs::path stream_data = root / "StreamUpload_Data";
        const fs::path schema_dir = root / "StreamUpload_Schemas";
        fs::create_directories(stream_data);
        fs::create_directories(schema_dir);
        std::ofstream(schema_dir / "6000.0.60f1.bin", std::ios::binary)
            .write(reinterpret_cast<const char*>(schema_bytes.data()), std::streamsize(schema_bytes.size()));
        std::ofstream(stream_data / "globalgamemanagers", std::ios::binary)
            .write(reinterpret_cast<const char*>(ggm_bytes.data()), std::streamsize(ggm_bytes.size()));
        std::ofstream(stream_data / "sharedassets0.assets", std::ios::binary)
            .write(reinterpret_cast<const char*>(sf_bytes.data()), std::streamsize(sf_bytes.size()));
        std::ofstream(stream_data / "sharedassets0.assets.resS", std::ios::binary)
            .write(reinterpret_cast<const char*>(res_s.data()), std::streamsize(res_s.size()));

        // Build a substitution pack listing path_id 103 (matched BC7 -> stored 16x16 DXT5) and path_id 104 (mismatched source hash).
        const fs::path spack_dir = stream_data / "radical-textures";
        fs::create_directories(spack_dir);
        const std::vector<uint8_t> stored_dxt5(16u * 16u, 0x5A);  // 16x16 DXT5 = 256 bytes
        std::vector<uint8_t> spack_cont;
        spack_cont.insert(spack_cont.end(), stored_dxt5.begin(), stored_dxt5.end());
        spack_cont.insert(spack_cont.end(), stored_dxt5.begin(), stored_dxt5.end());
        uint8_t own_103[32], own_104_bad[32], dxt5_sha[32];
        sha256(bc7_src.data(), bc7_src.size(), own_103);
        std::memset(own_104_bad, 0xEE, 32);
        sha256(stored_dxt5.data(), stored_dxt5.size(), dxt5_sha);

        W sw;
        sw.raw(reinterpret_cast<const uint8_t*>("RTXS"), 4);
        sw.le(1, 4);
        sw.le(0, 4);
        sw.str("stream upload test");
        sw.le(1, 4);
        sw.le(2, 4);
        sw.le(2, 4);
        sw.str("textures.bin");
        sw.le(spack_cont.size(), 8);
        sw.str("sharedassets0.assets");
        sw.str("sharedassets0.assets.resS");
        auto write_rec = [&](int64_t id, const char* nm, uint64_t src_off, const uint8_t* src_sha, uint64_t c_off) {
            sw.le(0, 4);
            sw.le(uint64_t(id), 8);
            sw.str(nm);
            sw.le(16, 4);
            sw.le(16, 4);
            sw.le(uint32_t(fmt::tex::BC7), 4);
            sw.le(1, 4);
            sw.le(uint32_t(bc7_src.size()), 4);
            sw.le(texture_subst::kStream, 1);
            sw.le(0, 1);
            sw.le(0, 2);
            sw.le(1, 4);
            sw.le(src_off, 8);
            sw.le(bc7_src.size(), 8);
            sw.raw(src_sha, 32);
            sw.le(texture_subst::kDXT5, 1);
            sw.le(texture_subst::kCodecNone, 1);
            sw.le(1, 1);
            sw.le(texture_subst::kLayoutLinear, 1);
            sw.le(16, 2);
            sw.le(16, 2);
            sw.le(0, 4);
            sw.le(c_off, 8);
            sw.le(stored_dxt5.size(), 8);
            sw.raw(dxt5_sha, 32);
        };
        write_rec(103, "packed_bc7", off_103, own_103, 0);
        write_rec(104, "mismatch_bc7", off_104, own_104_bad, stored_dxt5.size());
        std::ofstream(spack_dir / "textures.bin", std::ios::binary)
            .write(reinterpret_cast<const char*>(spack_cont.data()), std::streamsize(spack_cont.size()));
        std::ofstream(spack_dir / "manifest.bin", std::ios::binary)
            .write(reinterpret_cast<const char*>(sw.b.data()), std::streamsize(sw.b.size()));
        uint8_t spack_digest[32];
        sha256(sw.b.data(), sw.b.size(), spack_digest);

        static int g_stream_live_scratch = 0;
        class StreamScratchImg final : public gfx::DeviceImage {
        public:
            explicit StreamScratchImg(std::vector<uint8_t> buf) : buf_(std::move(buf)) {
                data_ = buf_.data();
                size_ = buf_.size();
                g_stream_live_scratch++;
            }
            ~StreamScratchImg() override { g_stream_live_scratch--; }

        private:
            std::vector<uint8_t> buf_;
        };
        class StreamMockDevice final : public gfx::Device {
        public:
            bool fail_scratch = false;
            bool support_bc7 = false;
            int create_texture_calls = 0;
            std::vector<size_t> scratch_alloc_sizes;
            std::vector<gfx::TextureDesc> created;
            std::vector<std::vector<uint8_t>> updated;

            bool texture_supported(const gfx::TextureDesc& d) const override {
                if (d.format == gfx::Format::BC7) return support_bc7;
                return d.format != gfx::Format::Unknown;
            }
            std::unique_ptr<gfx::DeviceImage> alloc_texture_decode_scratch(size_t bytes) override {
                scratch_alloc_sizes.push_back(bytes);
                if (fail_scratch || !bytes) return nullptr;
                return std::make_unique<StreamScratchImg>(std::vector<uint8_t>(bytes, 0));
            }
            std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& desc, const void*, size_t) override {
                create_texture_calls++;
                created.push_back(desc);
                auto t = std::make_unique<gfx::Texture>();
                t->desc = desc;
                return t;
            }
            void update_texture(gfx::Texture* t, int mip, const void* data, size_t) override {
                if (!t || !data) return;
                const int mw = std::max(1, t->desc.width >> mip);
                const int mh = std::max(1, t->desc.height >> mip);
                const size_t n = gfx::image_size(t->desc.format, mw, mh);
                const auto* p = static_cast<const uint8_t*>(data);
                updated.emplace_back(p, p + n);
            }
            void generate_mips(gfx::Texture*) override {}
            std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind, size_t, const void*, gfx::BufferUsage) override {
                return nullptr;
            }
            bool update_buffer(gfx::Buffer*, const void*, size_t) override { return false; }
            bool write_buffer(gfx::Buffer*, size_t, const void*, size_t) override { return false; }
            uint64_t insert_fence() override { return 1; }
            bool fence_done(uint64_t) override { return true; }
            std::unique_ptr<gfx::Program> create_program(gfx::Stage, const void*, size_t,
                                                         const gfx::ProgramLayout*) override {
                return nullptr;
            }
            void set_render_target(gfx::Texture*, gfx::Texture*) override {}
            void target_size(int& w, int& h) const override { w = 64; h = 64; }
            void set_viewport(const gfx::Viewport&) override {}
            void set_scissor(const gfx::Viewport&) override {}
            void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
            void set_constants(gfx::Stage, int, const void*, size_t) override {}
            void set_texture(gfx::Stage, int, gfx::Texture*) override {}
            void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
            void draw(const gfx::DrawCall&) override {}
            void backbuffer_size(int& w, int& h) const override { w = 64; h = 64; }
            void resize(int, int) override {}
            void present(int) override {}
            bool pump_events() override { return true; }
            bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
            void copy_texture(gfx::Texture*, gfx::Texture*) override {}
        };

        expect(assets::open(stream_data.generic_string(), schema_dir.generic_string()),
               "stream upload test: assets::open succeeds");
        serialize::SerializedFile* sf = assets::db().file("sharedassets0.assets");
        expect(sf != nullptr, "stream upload test: sharedassets0.assets opens");

        StreamMockDevice sdev;
        render::set_device_for_test(&sdev);
        static int64_t g_stream_fake_heap = -1;
        texture_subst::set_c_heap_probe_for_test([]() -> int64_t { return g_stream_fake_heap; });

        if (sf) {
            // 1a. Native RGBA32 (512 KiB) under low C-heap uses device scratch via fmt::decode_mip_stream_into.
            texture_subst::close();
            g_stream_fake_heap = int64_t(4) << 20;
            sdev.scratch_alloc_sizes.clear();
            sdev.updated.clear();
            {
                auto* t = new Texture2D();
                t->name = "native_rgba32";
                t->width = 512;
                t->height = 256;
                t->texture_format = fmt::tex::RGBA32;
                t->mip_count = 1;
                t->readable = false;
                t->source = {sf, 101};
                expect(t->gpu() != nullptr && g_stream_live_scratch == 0,
                       "stream_upload RGBA32 low-heap: uploads and releases scratch immediately");
                expect(sdev.scratch_alloc_sizes.size() == 1 && sdev.scratch_alloc_sizes[0] == rgba_src.size() &&
                           sdev.updated.size() == 1 && sdev.updated[0] == rgba_src,
                       "stream_upload RGBA32 low-heap: allocates device scratch and uploads exact bytes");
            }

            // 1b. Native RGB24 (384 KiB src -> 512 KiB decoded RGBA8) with SCRATCH_ALWAYS=1 uses device scratch.
            g_stream_fake_heap = -1;
            radical::test::set_env("RADICAL_TEXTURE_DECODE_SCRATCH_ALWAYS", "1");
            sdev.scratch_alloc_sizes.clear();
            sdev.updated.clear();
            {
                auto* t = new Texture2D();
                t->name = "native_rgb24";
                t->width = 512;
                t->height = 256;
                t->texture_format = fmt::tex::RGB24;
                t->mip_count = 1;
                t->readable = false;
                t->source = {sf, 102};
                expect(t->gpu() != nullptr && g_stream_live_scratch == 0,
                       "stream_upload RGB24 SCRATCH_ALWAYS=1: uploads and releases scratch immediately");
                expect(sdev.scratch_alloc_sizes.size() == 1 && sdev.scratch_alloc_sizes[0] == rgb24_want.size() &&
                           sdev.updated.size() == 1 && sdev.updated[0] == rgb24_want,
                       "stream_upload RGB24 SCRATCH_ALWAYS=1: expands into device scratch and uploads exact RGBA8");
            }
            radical::test::set_env("RADICAL_TEXTURE_DECODE_SCRATCH_ALWAYS", "");

            // 2a. Bound pack Load::Failed (both without and with bound_header) does NOT fall back to uncompressed BC7 decode!
            write_text(stream_data / texture_subst::kRequiredName, hex(spack_digest, 32) + "\n");
            expect(texture_subst::open_for_data(stream_data.generic_string(), ""),
                   "stream upload test: bound substitution pack opens");
            g_stream_fake_heap = int64_t(64) << 20;
            sdev.fail_scratch = true;
            sdev.create_texture_calls = 0;
            sdev.updated.clear();
            player::state.frame_count = 42;
            {
                auto* t = new Texture2D();
                t->name = "packed_bc7";
                t->width = 16;
                t->height = 16;
                t->texture_format = fmt::tex::BC7;
                t->mip_count = 1;
                t->readable = false;
                t->source = {sf, 103};
                texture_pack::inject_read_alloc_failures(1);
                expect(t->gpu() == nullptr, "Load::Failed: gpu() returns nullptr without fallback");
                expect(sdev.create_texture_calls == 0 && !t->source_loaded && t->dirty && t->upload_failed_frame == 42,
                       "Load::Failed: no uncompressed BC7 fallback texture created; stays dirty & throttled for frame 42");
                // Same frame: throttled (no new read/alloc attempt).
                sdev.fail_scratch = false;
                expect(t->gpu() == nullptr && sdev.create_texture_calls == 0,
                       "Load::Failed: same-frame retry is throttled by upload_failed_frame");
                // Next frame: retries and loads cleanly from substitution pack as DXT5 (BC3).
                player::state.frame_count = 43;
                expect(t->gpu() != nullptr && sdev.create_texture_calls == 1 &&
                           sdev.created.back().format == gfx::Format::BC3 && sdev.updated.size() == 1 &&
                           sdev.updated[0] == stored_dxt5 && t->source_loaded && !t->dirty,
                       "Load::Failed: next frame recovers cleanly from substitution pack");
            }
            // Same test with cached bound_header (load_bound_header returning Load::Failed).
            sdev.fail_scratch = true;
            sdev.create_texture_calls = 0;
            sdev.updated.clear();
            player::state.frame_count = 50;
            {
                serialize::unity::Texture2D hdr;
                hdr.name = "packed_bc7";
                hdr.width = 16;
                hdr.height = 16;
                hdr.texture_format = fmt::tex::BC7;
                hdr.mip_count = 1;
                hdr.complete_image_size = uint32_t(bc7_src.size());
                hdr.is_readable = false;
                hdr.stream_data.path = "sharedassets0.assets.resS";
                hdr.stream_data.offset = off_103;
                hdr.stream_data.size = uint32_t(bc7_src.size());
                auto* t = new Texture2D();
                t->name = "packed_bc7";
                t->width = 16;
                t->height = 16;
                t->texture_format = fmt::tex::BC7;
                t->mip_count = 1;
                t->readable = false;
                t->source = {sf, 103};
                texture_subst::remember_bound_header(*t, hdr);
                texture_pack::inject_read_alloc_failures(1);
                expect(t->gpu() == nullptr && sdev.create_texture_calls == 0 && !t->source_loaded && t->dirty &&
                           t->upload_failed_frame == 50,
                       "load_bound_header Load::Failed: no uncompressed fallback; stays dirty & throttled");
                sdev.fail_scratch = false;
                player::state.frame_count = 51;
                expect(t->gpu() != nullptr && sdev.created.back().format == gfx::Format::BC3 && t->source_loaded,
                       "load_bound_header Load::Failed: recovers cleanly on next frame");
            }

            // 2b. Unbound pack Load::Mismatch STILL falls back to the asset's own data (BC7 -> CPU RGBA8),
            //     and uses device scratch via bc::decode_stream_into when SCRATCH_ALWAYS=1.
            texture_subst::close();
            fs::remove(stream_data / texture_subst::kRequiredName);
            expect(texture_subst::open_for_data(stream_data.generic_string(), ""),
                   "stream upload test: unbound substitution pack opens");
            sdev.create_texture_calls = 0;
            sdev.created.clear();
            sdev.scratch_alloc_sizes.clear();
            radical::test::set_env("RADICAL_TEXTURE_DECODE_SCRATCH_ALWAYS", "1");
            player::state.frame_count = 60;
            {
                auto* t = new Texture2D();
                t->name = "mismatch_bc7";
                t->width = 16;
                t->height = 16;
                t->texture_format = fmt::tex::BC7;
                t->mip_count = 1;
                t->readable = false;
                t->source = {sf, 104};
                expect(t->gpu() != nullptr && sdev.create_texture_calls == 1 &&
                           sdev.created[0].format == gfx::Format::RGBA8 && t->source_loaded && !t->dirty &&
                           sdev.scratch_alloc_sizes.size() == 1 &&
                           sdev.scratch_alloc_sizes[0] == 16u * 16u * 4u && g_stream_live_scratch == 0,
                       "Load::Mismatch: preserves fallback (BC7 -> RGBA8) and uses device scratch via bc::decode_stream_into");
            }
            radical::test::set_env("RADICAL_TEXTURE_DECODE_SCRATCH_ALWAYS", "");
        }

        texture_subst::set_c_heap_probe_for_test(nullptr);
        render::set_device_for_test(nullptr);
        texture_subst::close();
    }

    if (g_failed) return 1;
    std::printf("texture_subst: all passed\n");
    return 0;
}
