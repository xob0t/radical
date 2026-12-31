// Unit tests for streaming large-object header reads, ByteReader::Stream, streaming format/BC
// decoders, and direct mip-by-mip Texture2D::gpu() uploads without full-object scratch copies.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "assets/assets.h"
#include "player/player.h"
#include "render/bc_decode.h"
#include "render/formats.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"
#include "serialize/io.h"
#include "test_assert.h"
#include "test_runner.h"
#ifdef _WIN32
#include "test_env.h"
#include "gfx/d3d11/hlsl.h"
#endif

namespace fs = std::filesystem;
using namespace radical;
using namespace radical::serialize;
namespace fmt = radical::render::fmt;
namespace bc = radical::render::bc;

namespace {

int g_passed = 0, g_failed = 0;

void expect(bool ok, const char* what) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        std::printf("FAILED: %s\n", what);
    }
}

void push_be32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(uint8_t(x >> 24));
    v.push_back(uint8_t(x >> 16));
    v.push_back(uint8_t(x >> 8));
    v.push_back(uint8_t(x));
}

void push_le16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(uint8_t(x));
    v.push_back(uint8_t(x >> 8));
}

void push_le32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(uint8_t(x));
    v.push_back(uint8_t(x >> 8));
    v.push_back(uint8_t(x >> 16));
    v.push_back(uint8_t(x >> 24));
}

void push_le64(std::vector<uint8_t>& v, uint64_t x) {
    push_le32(v, uint32_t(x));
    push_le32(v, uint32_t(x >> 32));
}

void push_rtts_str(std::vector<uint8_t>& v, const std::string& s) {
    push_le32(v, uint32_t(s.size()));
    v.insert(v.end(), s.begin(), s.end());
}

void push_unity_str(std::vector<uint8_t>& v, const std::string& s) {
    push_le32(v, uint32_t(s.size()));
    v.insert(v.end(), s.begin(), s.end());
    while (v.size() % 4) v.push_back(0);
}

struct NodeSpec {
    uint8_t level;
    const char* type;
    const char* name;
    int32_t byte_size;
    uint32_t meta_flag;
};

std::vector<uint8_t> build_schema() {
    std::vector<std::string> strings;
    std::unordered_map<std::string, uint32_t> str_idx;
    auto sid = [&](const std::string& s) -> uint32_t {
        auto it = str_idx.find(s);
        if (it != str_idx.end()) return it->second;
        uint32_t id = uint32_t(strings.size());
        strings.push_back(s);
        str_idx[s] = id;
        return id;
    };
    sid("");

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

    auto cube_nodes = tex_nodes;
    cube_nodes.front().type = "Cubemap";
    const std::vector<NodeSpec> font_nodes = {
        {0, "Font", "Base", -1, 0},
        {1, "string", "m_Name", -1, 0x8000},
        {2, "Array", "Array", -1, 0x4001},
        {3, "int", "size", 4, 1},
        {3, "char", "data", 1, 1},
        {1, "vector", "m_FontData", -1, 0x4000},
        {2, "Array", "Array", -1, 0x4000},
        {3, "int", "size", 4, 0},
        {3, "UInt8", "data", 1, 0},
    };

    struct ClassDef {
        int32_t id;
        const char* name;
        const std::vector<NodeSpec>* nodes;
    };
    const ClassDef classes[] = {
        {28, "Texture2D", &tex_nodes},
        {89, "Cubemap", &cube_nodes},
        {128, "Font", &font_nodes},
        {141, "BuildSettings", &bs_nodes},
    };
    for (const auto& c : classes) {
        sid(c.name);
        for (const auto& n : *c.nodes) {
            sid(n.type);
            sid(n.name);
        }
    }

    std::vector<uint8_t> out;
    out.insert(out.end(), {'R', 'T', 'T', 'S'});
    push_le32(out, 1);
    push_rtts_str(out, "6000.3.23f1");
    push_rtts_str(out, "synthetic streaming read schema");
    push_le32(out, uint32_t(strings.size()));
    for (const std::string& s : strings) push_rtts_str(out, s);
    push_le32(out, 0);
    push_le32(out, uint32_t(sizeof(classes) / sizeof(classes[0])));
    for (const auto& c : classes) {
        push_le32(out, uint32_t(c.id));
        push_le32(out, sid(c.name));
        push_le32(out, sid(""));
        push_le32(out, 0);
        push_le64(out, 0);
        push_le32(out, uint32_t(c.nodes->size()));
        for (const auto& n : *c.nodes) {
            out.push_back(n.level);
            out.push_back(0);
            push_le16(out, 1);
            push_le32(out, sid(n.type));
            push_le32(out, sid(n.name));
            push_le32(out, uint32_t(n.byte_size));
            push_le32(out, n.meta_flag);
        }
    }
    return out;
}

struct ObjSpec {
    int64_t path_id;
    int32_t class_id;
    std::vector<uint8_t> payload;
};

std::vector<uint8_t> build_serialized_file(const std::vector<ObjSpec>& objs) {
    std::vector<uint8_t> meta;
    const char* ver = "6000.3.23f1";
    meta.insert(meta.end(), ver, ver + std::strlen(ver) + 1);
    push_le32(meta, 5);
    meta.push_back(0);
    push_le32(meta, uint32_t(objs.size()));
    for (const auto& o : objs) {
        push_le32(meta, uint32_t(o.class_id));
        meta.push_back(0);
        meta.push_back(0xFF);
        meta.push_back(0xFF);
        for (int i = 0; i < 16; i++) meta.push_back(0);
    }
    push_le32(meta, uint32_t(objs.size()));
    while (meta.size() % 4) meta.push_back(0);

    uint32_t rel_off = 0;
    std::vector<uint8_t> payload_blob;
    for (size_t i = 0; i < objs.size(); i++) {
        push_le64(meta, uint64_t(objs[i].path_id));
        push_le32(meta, rel_off);
        push_le32(meta, uint32_t(objs[i].payload.size()));
        push_le32(meta, uint32_t(i));
        payload_blob.insert(payload_blob.end(), objs[i].payload.begin(), objs[i].payload.end());
        rel_off += uint32_t(objs[i].payload.size());
    }
    push_le32(meta, 0);
    push_le32(meta, 0);
    meta.push_back(0);

    const uint32_t header_size = 20;
    const uint32_t data_offset = (header_size + uint32_t(meta.size()) + 15u) & ~15u;
    const uint32_t file_size = data_offset + uint32_t(payload_blob.size());

    std::vector<uint8_t> file;
    push_be32(file, uint32_t(meta.size()));
    push_be32(file, file_size);
    push_be32(file, 17);
    push_be32(file, data_offset);
    file.push_back(0);
    file.push_back(0);
    file.push_back(0);
    file.push_back(0);
    file.insert(file.end(), meta.begin(), meta.end());
    file.resize(data_offset, 0);
    file.insert(file.end(), payload_blob.begin(), payload_blob.end());
    return file;
}

std::vector<uint8_t> make_texture2d_payload(const std::string& name, int width, int height, int32_t tex_fmt, int mips,
                                            bool readable, const std::vector<uint8_t>& image_bytes,
                                            const std::string& stream_path = "", uint64_t stream_offset = 0,
                                            uint32_t stream_size = 0, uint32_t image_count = 1) {
    std::vector<uint8_t> b;
    push_unity_str(b, name);
    push_le32(b, uint32_t(width));
    push_le32(b, uint32_t(height));
    push_le32(b, uint32_t(stream_size ? stream_size : image_bytes.size()) / image_count);
    push_le32(b, uint32_t(tex_fmt));
    push_le32(b, uint32_t(mips));
    b.push_back(readable ? 1 : 0);
    while (b.size() % 4) b.push_back(0);
    push_le32(b, image_count);
    push_le32(b, 2);  // m_TextureDimension can be 2 even for class 89
    push_le32(b, 1);  // filter
    push_le32(b, 1);  // aniso
    push_le32(b, 0);  // mip_bias
    push_le32(b, 1);  // wrap_u
    push_le32(b, 1);  // wrap_v
    push_le32(b, uint32_t(image_bytes.size()));
    b.insert(b.end(), image_bytes.begin(), image_bytes.end());
    while (b.size() % 4) b.push_back(0);
    push_le64(b, stream_offset);
    push_le32(b, stream_size);
    push_unity_str(b, stream_path);
    return b;
}

std::vector<uint8_t> make_font_payload(const std::string& name, const std::vector<uint8_t>& font_bytes) {
    std::vector<uint8_t> b;
    push_unity_str(b, name);
    push_le32(b, uint32_t(font_bytes.size()));
    b.insert(b.end(), font_bytes.begin(), font_bytes.end());
    while (b.size() % 4) b.push_back(0);
    return b;
}

struct ReadStats {
    uint64_t bytes_read = 0;
    uint64_t calls = 0;
    size_t max_read = 0;
    uint64_t forbidden_lo = 0, forbidden_hi = 0;
    bool touched_forbidden = false;
    void reset() {
        bytes_read = calls = max_read = 0;
        forbidden_lo = forbidden_hi = 0;
        touched_forbidden = false;
    }
};

class CountingFile final : public IFile {
public:
    CountingFile(std::vector<uint8_t> data, ReadStats* stats) : data_(std::move(data)), stats_(stats) {}
    uint64_t size() const override { return data_.size(); }
    bool read(uint64_t offset, void* dst, size_t len) override {
        if (offset > data_.size() || len > data_.size() - offset) return false;
        if (stats_) {
            stats_->calls++;
            stats_->bytes_read += len;
            if (len > stats_->max_read) stats_->max_read = len;
            if (stats_->forbidden_hi > stats_->forbidden_lo && offset + len > stats_->forbidden_lo &&
                offset < stats_->forbidden_hi)
                stats_->touched_forbidden = true;
        }
        if (len) std::memcpy(dst, data_.data() + offset, len);
        return true;
    }

private:
    std::vector<uint8_t> data_;
    ReadStats* stats_;
};

class CountingFileSystem final : public IFileSystem {
public:
    std::unordered_map<std::string, std::vector<uint8_t>> files;
    std::unordered_map<std::string, ReadStats> stats;

    std::unique_ptr<IFile> open(const std::string& path) override {
        auto it = files.find(path);
        if (it == files.end()) return nullptr;
        return std::make_unique<CountingFile>(it->second, &stats[path]);
    }
};

std::vector<uint8_t> make_pattern(size_t n, uint32_t seed) {
    std::vector<uint8_t> v(n);
    uint32_t x = seed;
    for (size_t i = 0; i < n; i++) {
        x = x * 1664525u + 1013904223u;
        v[i] = uint8_t(x >> 24);
    }
    return v;
}

// Minimal recording mock gfx::Device for verifying Texture2D::gpu() direct mip-by-mip upload.
class MockTexture final : public gfx::Texture {
public:
    std::vector<std::vector<uint8_t>> mips;
    std::vector<std::vector<std::vector<uint8_t>>> cube_faces;  // [face][mip]
};

class MockDevice final : public gfx::Device {
public:
    bool fail_create = false;
    bool clamp_mips_to_1 = false;
    bool support_bc7 = true;
    int max_side = 16384;
    int max_cube_side = 16384;
    int create_calls = 0;
    int update_calls = 0;

    int max_texture_side() const override { return max_side; }
    int max_cubemap_side(gfx::Format) const override { return max_cube_side; }
    std::unique_ptr<gfx::Texture> create_cubemap(const gfx::TextureDesc& desc, const gfx::Device::CubeReader& read) override {
        create_calls++;
        if (fail_create) return nullptr;
        auto t = std::make_unique<MockTexture>();
        t->desc = desc;
        const int mips = std::max(1, desc.mips);
        t->cube_faces.resize(6);
        std::vector<uint8_t> pixels;
        for (int face = 0; face < 6; ++face) {
            t->cube_faces[size_t(face)].resize(size_t(mips));
            for (int mip = 0; mip < mips; ++mip) {
                if (!read(face, mip, pixels)) return nullptr;
                t->cube_faces[size_t(face)][size_t(mip)] = pixels;
            }
        }
        return t;
    }
    bool texture_supported(const gfx::TextureDesc& d) const override {
        if (d.format == gfx::Format::BC7 && !support_bc7) return false;
        return true;
    }
    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& desc, const void* data, size_t) override {
        create_calls++;
        if (fail_create) return nullptr;
        auto t = std::make_unique<MockTexture>();
        t->desc = desc;
        if (clamp_mips_to_1 && t->desc.mips > 1) t->desc.mips = 1;
        t->mips.resize(size_t(std::max(1, t->desc.mips)));
        if (data) update_texture(t.get(), 0, data, 0);
        return t;
    }
    void update_texture(gfx::Texture* t, int mip, const void* data, size_t) override {
        update_calls++;
        auto* mt = static_cast<MockTexture*>(t);
        if (!mt || mip < 0 || size_t(mip) >= mt->mips.size() || !data) return;
        const int w = std::max(1, mt->desc.width >> mip);
        const int h = std::max(1, mt->desc.height >> mip);
        const size_t n = gfx::image_size(mt->desc.format, w, h);
        const auto* src = static_cast<const uint8_t*>(data);
        mt->mips[size_t(mip)].assign(src, src + n);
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
    void target_size(int& w, int& h) const override { w = 1280; h = 720; }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void set_constants(gfx::Stage, int, const void*, size_t) override {}
    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void draw(const gfx::DrawCall&) override {}
    void backbuffer_size(int& w, int& h) const override { w = 1280; h = 720; }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
};

// A scene drops its index before prewarm. Check the actual reads, since restoring and
// releasing the whole table per texture would also leave object_table_released() true.
void test_released_texture_sources() {
    const auto a = make_pattern(4 * 128 * 4, 5);
    const auto b = make_pattern(32 * 4, 6);
    const auto large = make_pattern(512 * 512 * 4, 7);
    ReadStats stats;
    auto bytes = build_serialized_file({
        {9, 128, std::vector<uint8_t>(128 * 1024)},  // keep block read-ahead away from metadata
        {4, 28, make_texture2d_payload("", 4, 128, fmt::tex::RGBA32, 1, false, a)},
        {3, 28, make_texture2d_payload("", 1, 32, fmt::tex::RGBA32, 1, true, b)},
        {5, 89, make_texture2d_payload("", 2, 2, fmt::tex::RGBA32, 1, false, make_pattern(96, 8), "", 0, 0, 6)},
        {6, 28, make_texture2d_payload("", 512, 512, fmt::tex::RGBA32, 1, false, large)},
    });
    auto& db = assets::db();
    auto file = SerializedFile::open(std::make_unique<CountingFile>(std::move(bytes), &stats), "level0", &db.schemas());
    expect(bool(file), "open synthetic scene for deferred texture reads");
    if (!file) return;
    std::unique_ptr<render::Texture2D> first, second, overflow;
    std::unique_ptr<render::Cubemap> cube;
    {
        assets::SceneLoadScope scope(file.get());
        auto load = [&](int id) { return assets::load(db.find(file.get(), id)); };
        first.reset(dynamic_cast<render::Texture2D*>(load(4)));
        second.reset(dynamic_cast<render::Texture2D*>(load(3)));
        cube.reset(dynamic_cast<render::Cubemap*>(load(5)));
        overflow.reset(dynamic_cast<render::Texture2D*>(load(6)));
    }
    expect(first && second && cube && overflow, "scene texture factories succeeded");
    if (!first || !second || !cube || !overflow) return;
    db.release_object_table(file.get());
    stats.reset();
    stats.forbidden_hi = file->data_offset();
    auto* gpu = static_cast<MockTexture*>(first->prewarm_gpu());
    expect(gpu && gpu->mips[0] == a, "prewarm reads the correct unnamed texture");
    std::vector<uint8_t> pixels;
    expect(second->read_rgba8(0, 0, 1, 32, pixels) && pixels == b, "readable scene texture retains its own bytes");
    expect(cube->gpu() != nullptr, "scene cubemap uploads after table release");
    expect(first->unload_asset_data() && first->gpu(), "re-upload after unloading a scene texture");
    expect(!stats.touched_forbidden && file->object_table_released(), "lazy texture reads never reload the scene index");

    gpu = static_cast<MockTexture*>(overflow->prewarm_gpu());
    expect(gpu && gpu->mips[0] == large && stats.touched_forbidden && file->object_table_released(),
           "overflow size resolves via the original side table and releases it again");
    expect(first->unload_asset_data(), "discard original texture before replacing source");
    first->source.path_id = 3;
    first->load_source();
    expect(first->pixels == b && file->object_table_released(), "replacement path id cannot reuse stale texture data");
}

void write_file(const fs::path& p, const std::vector<uint8_t>& bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
}

#ifdef _WIN32
// Use the same synthetic serialized files as the CPU tests. The twelve pixels read
// back from the material are the six axis directions at mip 0, then again at mip 1.
int test_cubemap() {
    using namespace radical::render;
    test::set_env("RADICAL_WINDOW", "hidden");
    test::set_env("RADICAL_AUDIO", "null");
    auto* dev = device();
    if (!dev) return 77;

    std::vector<uint8_t> argb, expected(12 * 4);
    for (int face = 0; face < 6; ++face) {
        for (int mip = 0; mip < 2; ++mip) {
            const uint8_t r = uint8_t(30 * face + 1), g = mip ? 207 : 37, b = uint8_t(240 - face);
            for (int i = 0; i < (mip ? 1 : 4); ++i) argb.insert(argb.end(), {255, r, g, b});
            const size_t pixel = (mip * 6 + face) * 4;
            expected[pixel] = r;
            expected[pixel + 1] = g;
            expected[pixel + 2] = b;
            expected[pixel + 3] = 255;
        }
    }
    test::TempDir tmp("radical_cubemap_test_");
    const auto root = tmp.path();
    write_file(root / "6000.3.23f1.bin", build_schema());
    write_file(root / "globalgamemanagers", build_serialized_file({{1, 141, {0, 0, 0, 0}}}));
    std::vector<uint8_t> stream(16, 0);
    stream.insert(stream.end(), argb.begin(), argb.end());
    // Distinguish the second draw from a stale binding of the inline cube.
    for (size_t i = 16; i < stream.size(); i += 4) stream[i] = 123;
    write_file(root / "cube.resS", stream);
    write_file(root / "sharedassets0.assets", build_serialized_file({
        {1, 89, make_texture2d_payload("Inline", 2, 2, fmt::tex::ARGB32, 2, false, argb, "", 0, 0, 6)},
        {2, 89, make_texture2d_payload("Stream", 2, 2, fmt::tex::ARGB32, 2, false, {},
                                       "cube.resS", 16, uint32_t(argb.size()), 6)},
        {3, 89, make_texture2d_payload("Short", 2, 2, fmt::tex::ARGB32, 2, false, {},
                                       "cube.resS", 16, uint32_t(argb.size() - 4), 6)},
        {4, 89, make_texture2d_payload("OneImage", 2, 2, fmt::tex::ARGB32, 2, false, argb)},
    }));
    if (!assets::open(root.string(), root.string())) return 1;
    auto* file = assets::db().file("sharedassets0.assets");
    if (!file) return 1;
    auto load = [&](int id) { return fast_object_cast<Texture>(assets::load(assets::db().find(file, id))); };
    auto* short_cube = load(3);
    expect(short_cube && !short_cube->gpu(), "truncated final face is never exposed");
    expect(!load(4), "one image cannot form a cubemap");

    Shader shader;
    shader.data = std::make_shared<ShaderData>();
    shader.data->ok = true;
    auto& pass = shader.data->subshaders.emplace_back().passes.emplace_back();
    pass.state.cull.value = 0;
    pass.state.zwrite.value = 0;
    auto& vs = pass.vs.variants.emplace_back();
    vs.program = gfx::compile_hlsl(dev, gfx::Stage::Vertex, R"(
        float4 main(float3 p : POSITION) : SV_Position { return float4(p.xy * 2 - 1, 0, 1); }
    )");
    auto& ps = pass.ps.variants.emplace_back();
    ps.program = gfx::compile_hlsl(dev, gfx::Stage::Fragment, R"(
        TextureCube env : register(t1);
        SamplerState samp : register(s1);
        float4 main(float4 p : SV_Position) : SV_Target {
            static const float3 axes[6] = {
                float3(1,0,0), float3(-1,0,0), float3(0,1,0),
                float3(0,-1,0), float3(0,0,1), float3(0,0,-1)
            };
            return env.SampleLevel(samp, axes[(int)p.x % 6], p.x >= 6 ? 1 : 0);
        }
    )");
    if (!vs.program || !ps.program) return 1;
    const auto prop = property_id("_Environment");
    ps.textures.push_back({prop, "_Environment", 1, 1, 4});
    Material mat;
    mat.shader = &shader;
    for (int id : {1, 2}) {
        auto* cube = load(id);
        if (!cube || !fast_object_cast<Cubemap>(cube) || fast_object_cast<Texture2D>(cube)) return 1;
        expect(cube == load(id) && cube->width == 2 && cube->height == 2 && cube->mip_count == 2,
               "class 89 keeps its identity and header");
        mat.props.set_texture(prop, cube);
        assets::db().release_object_table(file);
        RenderTexture target;
        target.width = 12;
        target.height = 1;
        target.color_format = fmt::R8G8B8A8_UNorm;
        if (!target.create()) return 1;
        blit(nullptr, &target, &mat, 0);
        std::vector<uint8_t> pixels;
        if (id == 2)
            for (size_t i = 3; i < expected.size(); i += 4) expected[i] = 123;
        expect(dev->read_pixels(target.color.get(), 0, 0, 12, 1, pixels) && pixels == expected,
               id == 1 ? "inline ARGB32 faces and mips" : "streamed ARGB32 faces and mips");
        expect(file->object_table_released(), "lazy cube read restores the released object table");
        if (!file->ensure_object_table()) return 1;
    }
    std::printf("cubemap tests: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
#endif

}  // namespace

RADICAL_TEST_MAIN(int argc, char** argv) {
#ifdef _WIN32
    if (argc == 2 && std::strcmp(argv[1], "cubemap") == 0) return test_cubemap();
#else
    (void)argc;
    (void)argv;
#endif
    // 1. ByteReader::Stream unit test: scalars, strings, cstr, large skip with zero I/O, large direct read.
    {
        std::vector<uint8_t> buf;
        push_le32(buf, 0x12345678u);
        push_unity_str(buf, "StreamingTest");
        const size_t gap_start = buf.size();
        const size_t gap_len = 256 * 1024;
        buf.resize(gap_start + gap_len, 0xAB);
        const std::vector<uint8_t> tail_bytes = make_pattern(8192, 99);
        buf.insert(buf.end(), tail_bytes.begin(), tail_bytes.end());
        const char* cstr_val = "end_marker";
        buf.insert(buf.end(), cstr_val, cstr_val + std::strlen(cstr_val) + 1);

        struct Ctx {
            const std::vector<uint8_t>* data;
            uint64_t bytes_read = 0;
            bool touched_mid_gap = false;
            size_t gap_lo, gap_hi;
        } ctx{&buf, 0, false, gap_start + 4096, gap_start + gap_len - 4096};

        uint8_t win[64];
        ByteReader::Stream st;
        st.read = [](void* p, uint64_t off, void* dst, size_t len) {
            auto* c = static_cast<Ctx*>(p);
            if (off > c->data->size() || len > c->data->size() - off) return false;
            if (off + len > c->gap_lo && off < c->gap_hi) c->touched_mid_gap = true;
            c->bytes_read += len;
            std::memcpy(dst, c->data->data() + off, len);
            return true;
        };
        st.ctx = &ctx;
        st.buf = win;
        st.buf_cap = sizeof win;

        ByteReader r(&st, buf.size(), false);
        expect(r.is_stream(), "ByteReader reports is_stream()");
        expect(r.u32() == 0x12345678u, "ByteReader::Stream reads u32");
        std::string s;
        expect(r.aligned_string(s) && s == "StreamingTest", "ByteReader::Stream reads aligned_string");
        expect(r.skip(gap_len), "ByteReader::Stream skips 256 KiB gap");
        std::vector<uint8_t> got_tail(tail_bytes.size());
        expect(r.bytes(got_tail.data(), got_tail.size()) && got_tail == tail_bytes,
               "ByteReader::Stream reads 8 KiB run directly into dst");
        std::string cs;
        expect(r.cstr(cs) && cs == "end_marker" && r.remaining() == 0 && r.ok(),
               "ByteReader::Stream reads cstr cleanly to EOF");
        expect(!ctx.touched_mid_gap, "ByteReader::Stream never reads skipped 256 KiB interior");
        expect(ctx.bytes_read < 16384, "ByteReader::Stream read far less than 256 KiB");
    }

    // 2. AssetDatabase streaming load_into() & object_name() on > 64 KiB Texture2D & Font objects.
    {
        CountingFileSystem cfs;
        const std::vector<uint8_t> schema_bin = build_schema();
        cfs.files["schemas/6000.3.23f1.bin"] = schema_bin;

        const std::vector<uint8_t> tex_pixels = make_pattern(512 * 512 * 4, 1);  // 1 MiB inline RGBA32
        const std::vector<uint8_t> font_data = make_pattern(256 * 1024, 2);      // 256 KiB inline Font
        cfs.files["data/sharedassets0.assets"] = build_serialized_file({
            {100, 28, make_texture2d_payload("BigInlineSheet", 512, 512, fmt::tex::RGBA32, 1, true, tex_pixels)},
            {200, 128, make_font_payload("BigCJKFont", font_data)},
        });

        AssetDatabase db(cfs, "data", "schemas");
        SerializedFile* sf = db.file("sharedassets0.assets");
        expect(sf != nullptr, "CountingFileSystem opens sharedassets0.assets");

        // Header-only load of 1 MiB inline Texture2D (BlockCache may fetch up to 64 KiB clusters at
        // the start and end of the object, so the interior pixel payload must never be touched).
        auto& st = cfs.stats["data/sharedassets0.assets"];
        st.reset();
        ObjectHandle th = db.find(sf, 100);
        st.forbidden_lo = th.offset() + 128 * 1024;
        st.forbidden_hi = th.offset() + th.size() - 128 * 1024;
        unity::Texture2D hdr;
        expect(db.load(th, hdr), "db.load succeeds on 1 MiB inline Texture2D");
        const ReadStats tex_hdr_stats = st;
        expect(hdr.name == "BigInlineSheet" && hdr.width == 512 && hdr.height == 512 &&
                   hdr.texture_format == fmt::tex::RGBA32 && hdr.mip_count == 1 && hdr.is_readable,
               "Texture2D header fields decoded accurately via stream");
        expect(hdr.image_data.size == tex_pixels.size(), "Texture2D BlobRef records exact 1 MiB size");
        expect(!tex_hdr_stats.touched_forbidden && tex_hdr_stats.bytes_read <= 192 * 1024,
               "Texture2D header read skips the interior 1 MiB pixel payload");
        expect(db.memory_stats().scratch.requested <= 64 * 1024,
               "AssetDatabase scratch never allocates for 1 MiB Texture2D");

        // Verify read_blob_range reads exact pixel bytes from the recorded BlobRef.
        std::vector<uint8_t> slice(4096);
        const uint64_t mid = 512 * 256 * 4;
        expect(db.read_blob_range(sf, hdr.image_data, mid, slice.data(), slice.size()) &&
                   std::memcmp(slice.data(), tex_pixels.data() + mid, slice.size()) == 0,
               "read_blob_range reads exact pixels at recorded BlobRef offset");

        // object_name() on 256 KiB Font stops right after m_Name.
        cfs.stats["data/sharedassets0.assets"].reset();
        ObjectHandle fh = db.find(sf, 200);
        const std::string fname = db.object_name(fh);
        const ReadStats font_name_stats = cfs.stats["data/sharedassets0.assets"];
        expect(fname == "BigCJKFont", "object_name() reads BigCJKFont");
        expect(font_name_stats.bytes_read < 64 * 1024,
               "object_name() on 256 KiB Font reads < 64 KiB (never reads font payload)");

        // Streaming OpCode::Bytes on 256 KiB Font reads exact bytes with no 256 KiB scratch buffer.
        struct FontRead {
            std::string name;
            std::vector<uint8_t> data;
        };
        const Field kFontFields[] = {
            RADICAL_SER_FIELD(FontRead, "m_Name", String, name),
            RADICAL_SER_FIELD(FontRead, "m_FontData", Bytes, data),
        };
        const FieldTable kFontTable = {"FontRead", kFontFields, 2};
        FontRead fr;
        expect(db.load_into(fh, kFontTable, &fr), "streaming load_into() succeeds for 256 KiB Bytes field");
        expect(fr.name == "BigCJKFont" && fr.data == font_data,
               "streaming OpCode::Bytes matches 256 KiB payload byte-for-byte");
        expect(db.memory_stats().scratch.requested <= 64 * 1024,
               "AssetDatabase scratch stays <= 64 KiB after 256 KiB Bytes load");
    }

    // 3. fmt::decode_stream and fmt::decode_mip_stream byte-for-byte parity with fmt::decode.
    {
        const int32_t formats[] = {
            fmt::tex::RGBA32, fmt::tex::RGB24, fmt::tex::ARGB32, fmt::tex::RGB565, fmt::tex::ARGB4444,
            fmt::tex::RGBA4444, fmt::tex::R16, fmt::tex::DXT1, fmt::tex::DXT5, fmt::tex::BC7,
        };
        const int W = 256, H = 128, MIPS = 4;  // 32768 pixels > 16384 chunk size
        for (int32_t tf : formats) {
            size_t total = 0;
            for (int m = 0; m < MIPS; m++) total += fmt::mip_size(tf, std::max(1, W >> m), std::max(1, H >> m));
            const std::vector<uint8_t> src = make_pattern(total + 19, uint32_t(tf) * 31u + 7u);
            auto reader = [&](uint64_t off, void* dst, size_t len) {
                if (off > src.size() || len > src.size() - off) return false;
                std::memcpy(dst, src.data() + off, len);
                return true;
            };
            gfx::Format f_ref{}, f_st{};
            std::vector<uint8_t> ref_out, st_out;
            const bool ok_ref = fmt::decode(tf, W, H, MIPS, src.data(), src.size(), f_ref, ref_out);
            const bool ok_st = fmt::decode_stream(tf, W, H, MIPS, 0, src.size(), reader, f_st, st_out);
            expect(ok_ref && ok_st && f_ref == f_st && ref_out == st_out,
                   "fmt::decode_stream matches fmt::decode byte-for-byte");

            // Check per-mip decode_mip_stream matches the exact slice in ref_out.
            size_t ref_pos = 0;
            uint64_t src_pos = 0;
            bool all_mips_match = true;
            std::vector<uint8_t> mip_buf;
            for (int m = 0; m < MIPS; m++) {
                const int mw = std::max(1, W >> m), mh = std::max(1, H >> m);
                if (!fmt::decode_mip_stream(tf, mw, mh, src_pos, reader, mip_buf)) {
                    all_mips_match = false;
                    break;
                }
                const size_t dst_n = gfx::image_size(f_ref, mw, mh);
                if (mip_buf.size() != dst_n || ref_pos + dst_n > ref_out.size() ||
                    std::memcmp(mip_buf.data(), ref_out.data() + ref_pos, dst_n) != 0) {
                    all_mips_match = false;
                    break;
                }
                ref_pos += dst_n;
                src_pos += fmt::mip_size(tf, mw, mh);
            }
            expect(all_mips_match && ref_pos == ref_out.size(),
                   "fmt::decode_mip_stream matches every mip slice byte-for-byte");
        }
    }

    // 4. bc::decode_stream byte-for-byte parity with bc::decode (POT, non-POT, shift 0/1/2).
    {
        const gfx::Format bc_formats[] = {
            gfx::Format::BC1, gfx::Format::BC3, gfx::Format::BC4, gfx::Format::BC5, gfx::Format::BC7,
        };
        const struct { int w, h, shift; } cases[] = {
            {16, 16, 0}, {13, 11, 0}, {16, 16, 1}, {13, 11, 2},
        };
        for (gfx::Format f : bc_formats) {
            const size_t block_bytes = (f == gfx::Format::BC1 || f == gfx::Format::BC4) ? 8 : 16;
            for (const auto& c : cases) {
                const int bw = (c.w + 3) / 4, bh = (c.h + 3) / 4;
                const size_t row_bytes = size_t(bw) * block_bytes;
                const std::vector<uint8_t> blocks = make_pattern(row_bytes * size_t(bh), uint32_t(f) * 13u + uint32_t(c.w));
                size_t max_chunk = 0;
                auto reader = [&](uint64_t off, void* dst, size_t len) {
                    if (len > max_chunk) max_chunk = len;
                    if (off > blocks.size() || len > blocks.size() - off) return false;
                    std::memcpy(dst, blocks.data() + off, len);
                    return true;
                };
                std::vector<uint8_t> ref_out, st_out;
                const bool ok_ref = bc::decode(f, c.w, c.h, blocks.data(), blocks.size(), ref_out, c.shift);
                const bool ok_st = bc::decode_stream(f, c.w, c.h, blocks.size(), reader, st_out, c.shift);
                expect(ok_ref && ok_st && ref_out == st_out && max_chunk == row_bytes,
                       "bc::decode_stream matches bc::decode byte-for-byte reading one block row at a time");
            }
        }
    }

    // 5. End-to-end Texture2D::gpu() direct streaming upload with MockDevice (RGB24 multi-mip, GXM mip-0 clamp,
    //    unsupported BC7 row-by-row decode, and OOM retry).
    {
        radical::test::TempDir tmp("radical_streaming_read_test_");
        const fs::path root = tmp.path();
        const fs::path data_dir = root / "data";
        const fs::path schema_dir = root / "schemas";

        const int W = 256, H = 128, MIPS = 3;
        size_t rgb24_total = 0;
        for (int m = 0; m < MIPS; m++) rgb24_total += fmt::mip_size(fmt::tex::RGB24, W >> m, H >> m);
        const std::vector<uint8_t> rgb24_raw = make_pattern(rgb24_total, 777);  // > 64 KiB
        const std::vector<uint8_t> bc7_raw = make_pattern(fmt::mip_size(fmt::tex::BC7, 256, 256), 888);  // 64 KiB+

        std::vector<uint8_t> bs_payload;
        push_le32(bs_payload, 1);
        push_unity_str(bs_payload, "Assets/Scene0.unity");

        write_file(schema_dir / "6000.3.23f1.bin", build_schema());
        write_file(data_dir / "globalgamemanagers", build_serialized_file({{1, 141, bs_payload}}));
        write_file(data_dir / "fail_mip0.resS", rgb24_raw);
        write_file(data_dir / "fail_mip1.resS", rgb24_raw);
        write_file(data_dir / "sharedassets0.assets",
                   build_serialized_file({
                       {10, 28, make_texture2d_payload("MipRGB24", W, H, fmt::tex::RGB24, MIPS, false, rgb24_raw)},
                       {11, 28, make_texture2d_payload("MipRGB24Gxm", W, H, fmt::tex::RGB24, MIPS, false, rgb24_raw)},
                       {12, 28, make_texture2d_payload("InlineBC7", 256, 256, fmt::tex::BC7, 1, false, bc7_raw)},
                       {13, 28, make_texture2d_payload("OomRGB24", W, H, fmt::tex::RGB24, MIPS, false, rgb24_raw)},
                       {14, 28,
                        make_texture2d_payload("FailMip0RGB24", W, H, fmt::tex::RGB24, MIPS, false, {},
                                               "fail_mip0.resS", 0, uint32_t(rgb24_raw.size()))},
                       {15, 28,
                        make_texture2d_payload("FailMip1RGB24", W, H, fmt::tex::RGB24, MIPS, false, {},
                                               "fail_mip1.resS", 0, uint32_t(rgb24_raw.size()))},
                       // Single-mip 8x8 RGBA32 cubemap (6 faces, each constant color per face)
                       {20, 89, [&] {
                            std::vector<uint8_t> raw;
                            for (int f = 0; f < 6; ++f)
                                for (int i = 0; i < 8 * 8; ++i) {
                                    raw.push_back(uint8_t(f * 30 + 10));
                                    raw.push_back(uint8_t(f * 20 + 20));
                                    raw.push_back(uint8_t(f * 10 + 30));
                                    raw.push_back(255);
                                }
                            return make_texture2d_payload("CubeRGBA1Mip", 8, 8, fmt::tex::RGBA32, 1, false, raw, "", 0,
                                                          0, 6);
                        }()},
                       // Single-mip 8x8 Alpha8 cubemap (6 faces)
                       {21, 89, [&] {
                            std::vector<uint8_t> raw;
                            for (int f = 0; f < 6; ++f)
                                raw.insert(raw.end(), 8 * 8, uint8_t(40 + f * 30));
                            return make_texture2d_payload("CubeA81Mip", 8, 8, fmt::tex::Alpha8, 1, false, raw, "", 0, 0,
                                                          6);
                        }()},
                       // Partial mip chain: 8x8 with 2 mips (8x8 + 4x4) shrunk to max_cube_side=2 -> uses mip 1 (4x4) + 1x CPU shrink
                       {22, 89, [&] {
                            std::vector<uint8_t> raw;
                            for (int f = 0; f < 6; ++f) {
                                // mip 0 (8x8): sentinel 10
                                for (int i = 0; i < 8 * 8; ++i) {
                                    raw.push_back(10); raw.push_back(10); raw.push_back(10); raw.push_back(255);
                                }
                                // mip 1 (4x4): face-distinct value 100 + f*20 (proves mip 1 was sampled, not mip 0)
                                for (int i = 0; i < 4 * 4; ++i) {
                                    raw.push_back(uint8_t(100 + f * 20)); raw.push_back(50); raw.push_back(25); raw.push_back(255);
                                }
                            }
                            return make_texture2d_payload("CubePartialMips", 8, 8, fmt::tex::RGBA32, 2, false, raw, "",
                                                          0, 0, 6);
                        }()},
                       // Single-mip 8x8 DXT1 cubemap exceeding max_texture_side=4 (cannot CPU box-downsample block format -> must clear source & not spin)
                       {23, 89, [&] {
                            const size_t face_sz = fmt::mip_size(fmt::tex::DXT1, 8, 8);
                            std::vector<uint8_t> raw(face_sz * 6, 0);
                            return make_texture2d_payload("CubeDXT1TooBig", 8, 8, fmt::tex::DXT1, 1, false, raw, "", 0,
                                                          0, 6);
                        }()},
                   }));

        expect(assets::open(data_dir.string(), schema_dir.string()), "assets::open succeeds for streaming upload test");
        SerializedFile* sf = assets::db().file("sharedassets0.assets");
        expect(sf != nullptr, "sharedassets0.assets opened");

        // Reference decoded RGB24 and BC7.
        gfx::Format ref_fmt{};
        std::vector<uint8_t> ref_rgb24_mips;
        expect(fmt::decode(fmt::tex::RGB24, W, H, MIPS, rgb24_raw.data(), rgb24_raw.size(), ref_fmt, ref_rgb24_mips),
               "reference RGB24 decode succeeds");
        std::vector<uint8_t> ref_bc7_rgba;
        expect(bc::decode(gfx::Format::BC7, 256, 256, bc7_raw.data(), bc7_raw.size(), ref_bc7_rgba),
               "reference BC7 decode succeeds");

        MockDevice dev;
        render::set_device_for_test(&dev);

        test_released_texture_sources();

        // 5a. Multi-mip RGB24 streaming upload (all 3 mips).
        {
            auto* tex = dynamic_cast<render::Texture2D*>(assets::load(assets::db().find(sf, 10)));
            expect(tex != nullptr && !tex->source_loaded && !tex->readable, "non-readable RGB24 stays lazy at load");
            gfx::Texture* gt = tex ? tex->gpu() : nullptr;
            auto* mt = static_cast<MockTexture*>(gt);
            expect(mt != nullptr && mt->mips.size() == size_t(MIPS) && tex->pixels.empty() && tex->source_loaded,
                   "streaming RGB24 gpu() uploads 3 mips and retains 0 CPU pixels");
            if (mt) {
                size_t pos = 0;
                bool ok = true;
                for (int m = 0; m < MIPS; m++) {
                    const size_t n = gfx::image_size(gfx::Format::RGBA8, W >> m, H >> m);
                    if (mt->mips[size_t(m)].size() != n ||
                        std::memcmp(mt->mips[size_t(m)].data(), ref_rgb24_mips.data() + pos, n) != 0)
                        ok = false;
                    pos += n;
                }
                expect(ok, "streamed RGB24 mip uploads are byte-identical to fmt::decode");
            }
        }

        // 5b. GXM-style mip-0 clamping uploads only mip 0.
        {
            dev.clamp_mips_to_1 = true;
            dev.update_calls = 0;
            auto* tex = dynamic_cast<render::Texture2D*>(assets::load(assets::db().find(sf, 11)));
            gfx::Texture* gt = tex ? tex->gpu() : nullptr;
            auto* mt = static_cast<MockTexture*>(gt);
            expect(mt != nullptr && mt->mips.size() == 1 && dev.update_calls == 1,
                   "GXM-style clamped mips uploads only mip 0");
            const size_t m0 = gfx::image_size(gfx::Format::RGBA8, W, H);
            expect(mt && mt->mips[0].size() == m0 &&
                       std::memcmp(mt->mips[0].data(), ref_rgb24_mips.data(), m0) == 0,
                   "GXM-style mip 0 is byte-identical");
            dev.clamp_mips_to_1 = false;
        }

        // 5c. Unsupported BC7 streams row-by-row via bc::decode_stream straight into RGBA8 upload.
        {
            dev.support_bc7 = false;
            auto* tex = dynamic_cast<render::Texture2D*>(assets::load(assets::db().find(sf, 12)));
            gfx::Texture* gt = tex ? tex->gpu() : nullptr;
            auto* mt = static_cast<MockTexture*>(gt);
            expect(mt != nullptr && mt->desc.format == gfx::Format::RGBA8 && mt->mips.size() == 1 &&
                       mt->mips[0] == ref_bc7_rgba && tex->pixels.empty(),
                   "unsupported BC7 streams via bc::decode_stream byte-identical to bc::decode");
            dev.support_bc7 = true;
        }

        // 5d. OOM on frame 1 retries cleanly on frame 2 without marking source_loaded prematurely.
        {
            dev.fail_create = true;
            dev.update_calls = 0;
            player::state.frame_count = 100;
            auto* tex = dynamic_cast<render::Texture2D*>(assets::load(assets::db().find(sf, 13)));
            expect(tex && tex->gpu() == nullptr && !tex->source_loaded && dev.update_calls == 0,
                   "OOM create_texture fails before uploading and leaves source_loaded false");
            // Same frame skips retry.
            const int creates_before = dev.create_calls;
            expect(tex && tex->gpu() == nullptr && dev.create_calls == creates_before,
                   "OOM texture is not retried on the same frame");
            // Next frame succeeds.
            dev.fail_create = false;
            player::state.frame_count = 101;
            gfx::Texture* gt = tex ? tex->gpu() : nullptr;
            auto* mt = static_cast<MockTexture*>(gt);
            const size_t m0 = gfx::image_size(gfx::Format::RGBA8, W, H);
            expect(mt != nullptr && tex->source_loaded && mt->mips.size() == size_t(MIPS) &&
                       mt->mips[0].size() == m0 && std::memcmp(mt->mips[0].data(), ref_rgb24_mips.data(), m0) == 0,
                   "OOM texture retries on the next frame and uploads byte-identically");
        }

        // 5e. Mip 0 read failure releases the partial GPU texture, throttles same-frame retries, and
        //     retries cleanly on the next frame once the stream becomes readable.
        {
            const fs::path ress0 = data_dir / "fail_mip0.resS";
            uint8_t tail = 0;
            unity::StreamRef prime0;
            prime0.path = "fail_mip0.resS";
            prime0.offset = 0;
            prime0.size = uint64_t(rgb24_raw.size());
            expect(assets::db().read_stream_range(prime0, rgb24_raw.size() - 1, &tail, 1),
                   "prime fail_mip0.resS open handle at full size");
            fs::resize_file(ress0, 0);

            dev.update_calls = 0;
            player::state.frame_count = 200;
            auto* tex = dynamic_cast<render::Texture2D*>(assets::load(assets::db().find(sf, 14)));
            expect(tex && tex->gpu() == nullptr && tex->tex == nullptr && !tex->source_loaded && tex->dirty &&
                       dev.update_calls == 0,
                   "mip 0 read failure releases partial GPU texture and stays retryable");
            const int creates_before = dev.create_calls;
            expect(tex && tex->gpu() == nullptr && dev.create_calls == creates_before,
                   "mip 0 read failure is throttled on the same frame");

            write_file(ress0, rgb24_raw);
            player::state.frame_count = 201;
            gfx::Texture* gt = tex ? tex->gpu() : nullptr;
            auto* mt = static_cast<MockTexture*>(gt);
            expect(mt != nullptr && tex->source_loaded && !tex->dirty && mt->mips.size() == size_t(MIPS),
                   "mip 0 failure retries cleanly on the next frame");
            if (mt) {
                size_t pos = 0;
                bool ok = true;
                for (int m = 0; m < MIPS; m++) {
                    const size_t n = gfx::image_size(gfx::Format::RGBA8, W >> m, H >> m);
                    if (mt->mips[size_t(m)].size() != n ||
                        std::memcmp(mt->mips[size_t(m)].data(), ref_rgb24_mips.data() + pos, n) != 0)
                        ok = false;
                    pos += n;
                }
                expect(ok, "retried mip 0 upload matches reference bytes across all mips");
            }
        }

        // 5f. Later-mip (mip 1) read failure releases the partial GPU texture (after mip 0 uploaded),
        //     throttles same-frame retries, and uploads every mip byte-identically on the next frame.
        {
            const fs::path ress1 = data_dir / "fail_mip1.resS";
            uint8_t tail = 0;
            unity::StreamRef prime1;
            prime1.path = "fail_mip1.resS";
            prime1.offset = 0;
            prime1.size = uint64_t(rgb24_raw.size());
            expect(assets::db().read_stream_range(prime1, rgb24_raw.size() - 1, &tail, 1),
                   "prime fail_mip1.resS open handle at full size");
            fs::resize_file(ress1, fmt::mip_size(fmt::tex::RGB24, W, H));

            dev.update_calls = 0;
            player::state.frame_count = 210;
            auto* tex = dynamic_cast<render::Texture2D*>(assets::load(assets::db().find(sf, 15)));
            expect(tex && tex->gpu() == nullptr && tex->tex == nullptr && !tex->source_loaded && tex->dirty &&
                       dev.update_calls == 1,
                   "mip 1 read failure releases partial texture after mip 0 and stays retryable");
            const int creates_before = dev.create_calls;
            expect(tex && tex->gpu() == nullptr && dev.create_calls == creates_before,
                   "mip 1 read failure is throttled on the same frame");

            write_file(ress1, rgb24_raw);
            player::state.frame_count = 211;
            gfx::Texture* gt = tex ? tex->gpu() : nullptr;
            auto* mt = static_cast<MockTexture*>(gt);
            expect(mt != nullptr && tex->source_loaded && !tex->dirty && mt->mips.size() == size_t(MIPS),
                   "mip 1 failure retries cleanly on the next frame");
            if (mt) {
                size_t pos = 0;
                bool ok = true;
                for (int m = 0; m < MIPS; m++) {
                    const size_t n = gfx::image_size(gfx::Format::RGBA8, W >> m, H >> m);
                    if (mt->mips[size_t(m)].size() != n ||
                        std::memcmp(mt->mips[size_t(m)].data(), ref_rgb24_mips.data() + pos, n) != 0)
                        ok = false;
                    pos += n;
                }
                expect(ok, "retried mip 1 upload matches reference bytes across all mips");
            }
        }

        // 5g. Cubemap::gpu() CPU box-downsampling for single-mip & partial-mip UNorm cubemaps,
        //     plus non-spinning failure when an unsupported format exceeds max_texture_side.
        {
            dev.clamp_mips_to_1 = false;
            dev.max_side = 16384;
            dev.max_cube_side = 2;

            // Single-mip 8x8 RGBA32 -> 2x2 RGBA8 (2 shrink steps)
            auto* c_rgba = dynamic_cast<render::Cubemap*>(assets::load(assets::db().find(sf, 20)));
            auto* mt_rgba = static_cast<MockTexture*>(c_rgba ? c_rgba->gpu() : nullptr);
            bool rgba_ok = mt_rgba && mt_rgba->desc.width == 2 && mt_rgba->desc.height == 2 && mt_rgba->desc.mips == 1 &&
                           mt_rgba->cube_faces.size() == 6;
            for (int f = 0; rgba_ok && f < 6; ++f) {
                const auto& px = mt_rgba->cube_faces[size_t(f)][0];
                if (px.size() != 2 * 2 * 4 || px[0] != uint8_t(f * 30 + 10) || px[1] != uint8_t(f * 20 + 20) ||
                    px[2] != uint8_t(f * 10 + 30) || px[3] != 255)
                    rgba_ok = false;
            }
            expect(rgba_ok, "Cubemap::gpu(): single-mip 8x8 RGBA32 box-downsamples to 2x2 across all 6 faces");

            // Single-mip 8x8 Alpha8 -> 2x2 A8 (1 channel)
            auto* c_a8 = dynamic_cast<render::Cubemap*>(assets::load(assets::db().find(sf, 21)));
            auto* mt_a8 = static_cast<MockTexture*>(c_a8 ? c_a8->gpu() : nullptr);
            bool a8_ok = mt_a8 && mt_a8->desc.width == 2 && mt_a8->desc.height == 2 && mt_a8->desc.mips == 1 &&
                         mt_a8->desc.format == gfx::Format::A8;
            for (int f = 0; a8_ok && f < 6; ++f) {
                const auto& px = mt_a8->cube_faces[size_t(f)][0];
                if (px.size() != 4 || px[0] != uint8_t(40 + f * 30)) a8_ok = false;
            }
            expect(a8_ok, "Cubemap::gpu(): single-mip 8x8 Alpha8 cookie box-downsamples to 2x2 A8");

            // Partial mip chain (8x8 + 4x4) with max_cube_side=2: skips to mip 1 (4x4), then 1x CPU shrink -> 2x2
            auto* c_part = dynamic_cast<render::Cubemap*>(assets::load(assets::db().find(sf, 22)));
            auto* mt_part = static_cast<MockTexture*>(c_part ? c_part->gpu() : nullptr);
            bool part_ok = mt_part && mt_part->desc.width == 2 && mt_part->desc.height == 2 && mt_part->desc.mips == 1;
            for (int f = 0; part_ok && f < 6; ++f) {
                const auto& px = mt_part->cube_faces[size_t(f)][0];
                if (px.size() != 16 || px[0] != uint8_t(100 + f * 20) || px[1] != 50 || px[2] != 25) part_ok = false;
            }
            expect(part_ok, "Cubemap::gpu(): partial mip chain skips to smallest stored mip then box-downsamples");

            // Block-compressed single-mip 8x8 exceeding max_texture_side=4: fails permanently (clears source) instead of spinning
            dev.max_side = 4;
            dev.max_cube_side = 4;
            auto* c_big = dynamic_cast<render::Cubemap*>(assets::load(assets::db().find(sf, 23)));
            expect(c_big && c_big->gpu() == nullptr && !c_big->source,
                   "Cubemap::gpu(): oversized non-UNorm cubemap clears source and does not spin per draw");
        }

        render::set_device_for_test(nullptr);
    }

    std::printf("streaming_read tests: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
