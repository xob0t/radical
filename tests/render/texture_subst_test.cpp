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
#include "gfx/device.h"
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
    // An LZ4 run of 0x40 (one literal, a distance-one match and five trailing literals).
    const size_t start = container.size();
    container.insert(container.end(), {0x1f, 0x40, 1, 0});
    constexpr size_t extra = 256 * 256 * 4 - 1 - 19 - 5;
    container.insert(container.end(), extra / 255, 255);
    container.insert(container.end(), {uint8_t(extra % 255), 0x50, 0x40, 0x40, 0x40, 0x40, 0x40});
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
                    {4, "r", 2, 2, 48, 16, texture_subst::kInline, texture_subst::kApprovedReadable},
                    {5, "lz4", 256, 256, start, container.size() - start, texture_subst::kStream, 0}};
    W w;
    w.raw(reinterpret_cast<const uint8_t*>("RTXS"), 4);
    w.le(1, 4);
    w.le(0, 4);
    w.str("test build");
    w.le(1, 4);
    w.le(2, 4);
    w.le(4, 4);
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
        w.le(t.id == 5 ? texture_subst::kCodecLz4 : texture_subst::kCodecNone, 1);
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
    check();
    expect(miss(), "bound header reuse defaults off");
    radical::test::set_env("RADICAL_TEXTURE_SUBST_REUSE_HEADER", "1");
    const auto manifest = data / "radical-textures" / "manifest.bin";
    expect(open_for_data(data.parent_path().generic_string(), manifest.generic_string()), "unbound explicit pack opens");
    check();
    expect(miss(), "unbound pack must still check the source bytes");
    radical::test::set_env("RADICAL_TEXTURE_SUBST_VERIFY", "1");
    expect(open_for_data(data.generic_string(), ""), "enable header reuse and stored verification");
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

int main() {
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
    {
        MockPalettedDevice dev;
        render::set_device_for_test(&dev);
        Texture2D tex;
        auto decode = [&] {
            return texture_subst::load(tex, "sharedassets0.assets", 5, asset(5, "lz4"), [](uint8_t digest[32]) {
                sha256(kOwn.data(), kOwn.size(), digest);
                return true;
            });
        };
        texture_pack::inject_read_alloc_failures(1);
        expect(decode() == Load::NoMemory && !tex.decoded_texels, "temporary allocation failure is retryable");
        expect(decode() == Load::Loaded && tex.decoded_texels && tex.pixels.empty(), "large LZ4 decode uses scratch");
        expect(tex.gpu() && dev.uploaded.size() == 1 && dev.uploaded[0] == std::vector<uint8_t>(256 * 256 * 4, 0x40)
                   && !tex.decoded_texels, "direct upload consumes and releases the decoded texels");
        expect(decode() == Load::Loaded && tex.decoded_texels, "decode again before reset");
        tex.reinitialize(2, 2, false, 0);
        expect(!tex.decoded_texels, "reset releases a pending decode");
        render::set_device_for_test(nullptr);
    }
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
        std::fstream(bin_path, std::ios::binary | std::ios::in | std::ios::out).put(char(0x40 ^ 0xff));
        expect(texture_subst::open_for_data(data.generic_string(), ""), "corrupted bound pack opens (size unchanged)");
        expect(load(1, asset(1, "a"), {}) == Load::Failed,
               "bound + VERIFY=1 rejects corrupted stored bytes");
        texture_subst::close();

        // Restore textures.bin and reset env var.
        std::fstream(bin_path, std::ios::binary | std::ios::in | std::ios::out).put(char(0x40));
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

    if (g_failed) return 1;
    std::printf("texture_subst: all passed\n");
    return 0;
}
