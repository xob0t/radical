// Cold-texture CDRAM LRU eviction fallback (render/scene_prewarm.h, RADICAL_CDRAM_LRU_EVICT).
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "assets/assets.h"
#include "assets/scene.h"
#include "core/object.h"
#include "gfx/device.h"
#include "render/camera.h"
#include "render/formats.h"
#include "render/material.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "render/scene_prewarm.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "serialize/asset_db.h"
#include "test_assert.h"
#include "test_env.h"
#include "test_runner.h"

namespace fs = std::filesystem;
using namespace radical;
using namespace radical::render;
using namespace radical::serialize;

namespace {

int g_passed = 0;
int g_failed = 0;

void expect(bool ok, const char* msg) {
    if (ok) {
        g_passed++;
    } else {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        g_failed++;
    }
}

// --- minimal synthetic Unity format-17 SerializedFile + RTTS schema builder ---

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

    struct ClassDef {
        int32_t id;
        const char* name;
        const std::vector<NodeSpec>* nodes;
    };
    const ClassDef classes[] = {
        {28, "Texture2D", &tex_nodes},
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
    push_rtts_str(out, "synthetic cdram lru test schema");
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

std::vector<uint8_t> make_rgba_pattern(int w, int h, uint8_t tag) {
    std::vector<uint8_t> px(size_t(w) * size_t(h) * 4);
    for (size_t i = 0; i < size_t(w) * size_t(h); i++) {
        px[i * 4 + 0] = tag;
        px[i * 4 + 1] = uint8_t(i & 0xffu);
        px[i * 4 + 2] = uint8_t((i >> 8) & 0xffu);
        px[i * 4 + 3] = 0xffu;
    }
    return px;
}

std::vector<uint8_t> make_texture2d_payload(const std::string& name, int width, int height, bool readable,
                                            const std::vector<uint8_t>& rgba32) {
    std::vector<uint8_t> b;
    push_unity_str(b, name);
    push_le32(b, uint32_t(width));
    push_le32(b, uint32_t(height));
    push_le32(b, uint32_t(rgba32.size()));
    push_le32(b, 4);  // TextureFormat::RGBA32
    push_le32(b, 1);  // mip_count
    b.push_back(readable ? 1 : 0);
    while (b.size() % 4) b.push_back(0);
    push_le32(b, 0);
    push_le32(b, 1);
    push_le32(b, 0);
    push_le32(b, 1);
    push_le32(b, 1);
    push_le32(b, uint32_t(rgba32.size()));
    b.insert(b.end(), rgba32.begin(), rgba32.end());
    while (b.size() % 4) b.push_back(0);
    push_le64(b, 0);
    push_le32(b, 0);
    push_unity_str(b, "");
    return b;
}

void write_file(const fs::path& p, const std::vector<uint8_t>& bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
}

// --- Fake CDRAM-budgeted gfx::Device mirroring GxmDevice's alloc/reclaim/retire/forget contract ---

class CdramBudgetDevice;

struct FakeTex : gfx::Texture {
    CdramBudgetDevice* owner = nullptr;
    size_t bytes = 0;
    bool in_fast = true;
    bool ever_used = false;
    uint64_t last_use = 0;
    std::vector<uint8_t> mip0;
    ~FakeTex() override;
};

struct FakeBuf : gfx::Buffer {};
struct FakeProg : gfx::Program {};

class CdramBudgetDevice final : public gfx::Device {
public:
    size_t fast_budget = SIZE_MAX;
    size_t fast_used = 0;
    size_t slow_used = 0;
    int reclaim_calls = 0;
    int spill_count = 0;
    int draw_calls = 0;
    uint64_t current_scene = 2;
    uint64_t completed_scene = 1;
    bool saw_dangling_bind = false;
    bool force_next_in_slow = false;
    std::unordered_set<const gfx::Texture*> live;
    const gfx::Texture* bound[2][16] = {};

    void forget_tex(const FakeTex* t) {
        live.erase(t);
        for (auto& stage : bound)
            for (const gfx::Texture*& slot : stage)
                if (slot == t) slot = nullptr;
        if (t->in_fast) fast_used -= std::min(fast_used, t->bytes);
        else slow_used -= std::min(slow_used, t->bytes);
    }

    size_t texture_memory_for(const gfx::TextureDesc& d) override {
        return gfx::image_size(d.format, std::max(1, d.width), std::max(1, d.height));
    }
    size_t texture_memory(const gfx::Texture* t) override {
        return t ? static_cast<const FakeTex*>(t)->bytes : 0;
    }
    bool texture_in_fast_memory(const gfx::Texture* t) const override {
        return !t || static_cast<const FakeTex*>(t)->in_fast;
    }
    bool texture_ever_used(const gfx::Texture* t) const override {
        return t && static_cast<const FakeTex*>(t)->ever_used;
    }
    uint64_t texture_fence(const gfx::Texture* t) override {
        return t ? static_cast<const FakeTex*>(t)->last_use : 0;
    }
    bool texture_bound(const gfx::Texture* t) override {
        if (!t) return false;
        for (const auto& stage : bound)
            for (const gfx::Texture* slot : stage)
                if (slot == t) return true;
        return false;
    }

    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& desc, const void* data, size_t) override {
        const size_t bytes = texture_memory_for(desc);
        bool in_fast = true;
        if (force_next_in_slow) {
            force_next_in_slow = false;
            in_fast = false;
        } else {
            for (;;) {
                if (fast_used + bytes <= fast_budget) {
                    in_fast = true;
                    break;
                }
                if (desc.no_reclaim) {
                    in_fast = false;
                    break;
                }
                reclaim_calls++;
                if (gfx::reclaim_memory(bytes) == 0) {
                    in_fast = false;
                    break;
                }
            }
            if (!in_fast && desc.fast_memory_only) return nullptr;
        }
        auto t = std::make_unique<FakeTex>();
        t->owner = this;
        t->desc = desc;
        t->bytes = bytes;
        t->in_fast = in_fast;
        if (in_fast) fast_used += bytes;
        else {
            slow_used += bytes;
            spill_count++;
        }
        live.insert(t.get());
        if (data) update_texture(t.get(), 0, data, 0);
        return t;
    }

    void update_texture(gfx::Texture* tex, int mip, const void* data, size_t) override {
        auto* t = static_cast<FakeTex*>(tex);
        if (!t || mip != 0 || !data) return;
        t->mip0.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + t->bytes);
    }
    void generate_mips(gfx::Texture*) override {}
    std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind k, size_t sz, const void*, gfx::BufferUsage u) override {
        auto b = std::make_unique<FakeBuf>();
        b->kind = k;
        b->size = sz;
        b->usage = u;
        return b;
    }
    bool update_buffer(gfx::Buffer*, const void*, size_t) override { return true; }
    bool write_buffer(gfx::Buffer*, size_t, const void*, size_t) override { return true; }
    uint64_t insert_fence() override { return current_scene; }
    bool fence_done(uint64_t f) override { return f <= completed_scene; }
    std::unique_ptr<gfx::Program> create_program(gfx::Stage, const void*, size_t, const gfx::ProgramLayout*) override {
        return std::make_unique<FakeProg>();
    }
    void set_render_target(gfx::Texture*, gfx::Texture*) override {}
    void target_size(int& w, int& h) const override {
        w = 960;
        h = 544;
    }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void set_constants(gfx::Stage, int, const void*, size_t) override {}
    void set_texture(gfx::Stage stage, int slot, gfx::Texture* tex) override {
        if (slot < 0 || slot >= 16) return;
        const int st = stage == gfx::Stage::Vertex ? 0 : 1;
        bound[st][slot] = tex;
        if (tex) {
            if (live.count(tex) == 0) {
                saw_dangling_bind = true;
            } else {
                auto* ft = static_cast<FakeTex*>(tex);
                ft->ever_used = true;
                ft->last_use = current_scene;
            }
        }
    }
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void draw(const gfx::DrawCall&) override { draw_calls++; }
    void backbuffer_size(int& w, int& h) const override {
        w = 960;
        h = 544;
    }
    void resize(int, int) override {}
    void present(int) override {
        completed_scene = current_scene;
        current_scene++;
    }
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
};

FakeTex::~FakeTex() {
    if (owner) owner->forget_tex(this);
}

void advance_frames(int n) {
    for (int i = 0; i < n; i++) present_frame();
}

Texture2D* make_runtime_tex(int w, int h, const char* name, bool make_non_readable) {
    auto* t = new Texture2D();
    t->name = name;
    t->reinitialize(w, h, false, 0xffffffffu);
    if (make_non_readable) t->apply(false, true);
    return t;
}

Shader* make_simple_shader(gfx::Device& dev) {
    auto* sh = new Shader();
    sh->data = std::make_shared<ShaderData>();
    SubShader sub;
    ShaderPass pass;
    pass.type = 0;
    ProgramVariant vs;
    vs.materialized = true;
    vs.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
    pass.vs.variants.push_back(std::move(vs));
    ProgramVariant ps;
    ps.materialized = true;
    ps.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
    TexBinding tb;
    tb.prop = property_id("_MainTex");
    tb.name = "_MainTex";
    tb.slot = 0;
    tb.sampler_slot = -1;
    tb.dim = 2;
    ps.textures.push_back(tb);
    pass.ps.variants.push_back(std::move(ps));
    sub.passes.push_back(std::move(pass));
    sh->data->subshaders.push_back(std::move(sub));
    return sh;
}

}  // namespace

RADICAL_TEST_MAIN() {
    radical::test::TempDir tmp("radical_cdram_lru_eviction_test_");
    const fs::path root = tmp.path();
    const fs::path data_dir = root / "data";
    const fs::path schema_dir = root / "schemas";

    // Build a real synthetic Unity asset file with reloadable Texture2Ds:
    //   10: old_small (32x32, 4 KiB, non-readable)
    //   11: old_big   (64x64, 16 KiB, non-readable)
    //   12: mid_tex   (64x64, 16 KiB, non-readable)
    //   13: recent_tex(64x64, 16 KiB, non-readable)
    //   14: readable_asset (64x64, 16 KiB, readable=true)
    //   15: mutated_asset  (64x64, 16 KiB, readable=true -> mutated & applied non-readable)
    //   16: slow_asset     (64x64, 16 KiB, non-readable, placed in LPDDR)
    //   17: inflight_asset (64x64, 16 KiB, non-readable, GPU fence still in flight)
    //   18: switch_asset   (64x64, 16 KiB, non-readable, for RADICAL_CDRAM_LRU_EVICT=0 test)
    const std::vector<uint8_t> px_old_small = make_rgba_pattern(32, 32, 0x11);
    const std::vector<uint8_t> px_old_big = make_rgba_pattern(64, 64, 0x22);
    const std::vector<uint8_t> px_mid = make_rgba_pattern(64, 64, 0x33);
    const std::vector<uint8_t> px_recent = make_rgba_pattern(64, 64, 0x44);
    const std::vector<uint8_t> px_readable = make_rgba_pattern(64, 64, 0x55);
    const std::vector<uint8_t> px_mutated = make_rgba_pattern(64, 64, 0x66);
    const std::vector<uint8_t> px_slow = make_rgba_pattern(64, 64, 0x77);
    const std::vector<uint8_t> px_inflight = make_rgba_pattern(64, 64, 0x88);
    const std::vector<uint8_t> px_switch = make_rgba_pattern(64, 64, 0x99);
    const std::vector<uint8_t> px_trigger = make_rgba_pattern(64, 64, 0xAA);

    std::vector<uint8_t> bs_payload;
    push_le32(bs_payload, 1);
    push_unity_str(bs_payload, "Assets/Scene0.unity");

    write_file(schema_dir / "6000.3.23f1.bin", build_schema());
    write_file(data_dir / "globalgamemanagers", build_serialized_file({{1, 141, bs_payload}}));
    write_file(data_dir / "level0", build_serialized_file({
        {10, 28, make_texture2d_payload("old_small", 32, 32, false, px_old_small)},
        {11, 28, make_texture2d_payload("old_big", 64, 64, false, px_old_big)},
        {12, 28, make_texture2d_payload("mid_tex", 64, 64, false, px_mid)},
        {13, 28, make_texture2d_payload("recent_tex", 64, 64, false, px_recent)},
        {14, 28, make_texture2d_payload("readable_asset", 64, 64, true, px_readable)},
        {15, 28, make_texture2d_payload("mutated_asset", 64, 64, true, px_mutated)},
        {16, 28, make_texture2d_payload("slow_asset", 64, 64, false, px_slow)},
        {17, 28, make_texture2d_payload("inflight_asset", 64, 64, false, px_inflight)},
        {18, 28, make_texture2d_payload("switch_asset", 64, 64, false, px_switch)},
        {19, 28, make_texture2d_payload("trigger_asset", 64, 64, false, px_trigger)},
    }));

    expect(assets::open(data_dir.string(), schema_dir.string()), "assets::open succeeds on synthetic data");

    CdramBudgetDevice dev;
    set_device_for_test(&dev);
    ensure_prewarm_reclaim_installed();
    reset_cold_texture_reclaim_stats_for_test();

    assets::LoadedScene scene;
    expect(assets::load_scene(0, scene), "assets::load_scene(0) succeeds");

    std::unordered_map<std::string, Texture2D*> by_name;
    for (Object* o : scene.standalone_objects) {
        if (auto* t = dynamic_cast<Texture2D*>(o)) by_name[t->name] = t;
    }
    Texture2D* tex_old_small = by_name["old_small"];
    Texture2D* tex_old_big = by_name["old_big"];
    Texture2D* tex_mid = by_name["mid_tex"];
    Texture2D* tex_recent = by_name["recent_tex"];
    Texture2D* tex_readable = by_name["readable_asset"];
    Texture2D* tex_mutated = by_name["mutated_asset"];
    Texture2D* tex_slow = by_name["slow_asset"];
    Texture2D* tex_inflight = by_name["inflight_asset"];
    Texture2D* tex_switch = by_name["switch_asset"];
    Texture2D* tex_trigger = by_name["trigger_asset"];
    expect(tex_old_small && tex_old_big && tex_mid && tex_recent && tex_readable && tex_mutated &&
               tex_slow && tex_inflight && tex_switch && tex_trigger,
           "all synthetic Texture2D assets loaded");

    // Ineligible non-asset textures: runtime new Texture2D (non-readable), LoadImage-style texture,
    // RenderTexture (non-temporary), and script-mutated serialized asset.
    Texture2D* tex_runtime = make_runtime_tex(64, 64, "runtime_tex", true);
    Texture2D* tex_loadimg = new Texture2D();
    tex_loadimg->name = "loadimg_tex";
    tex_loadimg->set_loaded_image(64, 64, make_rgba_pattern(64, 64, 0xBB));
    tex_loadimg->apply(true, true);

    auto* scene_rt = new RenderTexture();
    scene_rt->name = "scene_rt";
    scene_rt->width = 64;
    scene_rt->height = 64;
    expect(scene_rt->create(), "scene RenderTexture created");

    // Mutate tex_mutated via SetPixels path + Apply(false, true): detaches source -> ineligible.
    tex_mutated->cpu_rgba8();
    tex_mutated->pixels[0] = 0xFE;
    tex_mutated->apply(false, true);
    expect(!tex_mutated->source && !tex_mutated->readable && tex_mutated->tex != nullptr,
           "mutated serialized texture detaches source and stays resident");

    // Advance to frame 10 and draw old_small, old_big, readable, runtime, loadimg, mutated, slow, inflight.
    advance_frames(10);
    expect(tex_old_small->gpu() != nullptr, "old_small uploads on frame 10");
    expect(tex_old_big->gpu() != nullptr, "old_big uploads on frame 10");
    expect(tex_readable->gpu() != nullptr, "readable_asset uploads on frame 10");
    expect(tex_runtime->gpu() != nullptr, "runtime_tex ready on frame 10");
    expect(tex_loadimg->gpu() != nullptr, "loadimg_tex ready on frame 10");
    expect(tex_mutated->gpu() != nullptr, "mutated_asset ready on frame 10");
    dev.force_next_in_slow = true;
    expect(tex_slow->gpu() != nullptr && !dev.texture_in_fast_memory(tex_slow->tex.get()),
           "slow_asset placed in slow memory (LPDDR)");
    expect(tex_inflight->gpu() != nullptr, "inflight_asset uploads on frame 10");

    // Leave tex_old_big bound in a stale secondary device texture slot (slot 2) to verify cleanup on eviction.
    dev.set_texture(gfx::Stage::Fragment, 2, tex_old_big->tex.get());
    const gfx::Texture* old_big_ptr = tex_old_big->tex.get();
    expect(dev.texture_bound(old_big_ptr), "old_big is bound in device slot 2 before eviction");

    // Advance to frame 30 and draw mid_tex.
    advance_frames(20);
    expect(tex_mid->gpu() != nullptr, "mid_tex uploads on frame 30");

    // Advance to frame 150 and draw recent_tex.
    advance_frames(120);
    expect(tex_recent->gpu() != nullptr, "recent_tex uploads on frame 150");

    // Advance to frame 200:
    //   old_small, old_big, readable, runtime, loadimg, mutated, slow, inflight: idle 190 frames (>= 120)
    //   mid_tex: idle 170 frames (>= 120)
    //   recent_tex: idle 50 frames (< 120)
    advance_frames(50);

    // Pin inflight_asset with a future GPU fence not yet completed (must be skipped for GPU sync safety).
    static_cast<FakeTex*>(tex_inflight->tex.get())->last_use = dev.current_scene;
    expect(!dev.fence_done(dev.texture_fence(tex_inflight->tex.get())),
           "inflight_asset fence is genuinely incomplete");

    // --- Test 1: Not triggered when CDRAM allocation succeeds ---
    {
        const size_t used_before = dev.fast_used;
        dev.fast_budget = used_before + 32 * 1024;  // plenty of room
        dev.reclaim_calls = 0;
        Texture2D* fits = make_runtime_tex(32, 32, "fits_in_cdram", true);
        expect(fits->tex != nullptr && dev.texture_in_fast_memory(fits->tex.get()),
               "T1: texture fits in CDRAM without spilling");
        expect(dev.reclaim_calls == 0, "T1: reclaim_memory not called when CDRAM fits");
        expect(cold_texture_reclaim_stats().evictions == 0, "T1: 0 cold evictions when CDRAM fits");
        expect(tex_old_big->tex != nullptr && tex_old_small->tex != nullptr && tex_mid->tex != nullptr,
               "T1: cold textures untouched when allocation succeeds");
    }

    // --- Test 2: Priority order — never-drawn prewarmed textures & idle temp RTs go BEFORE cold LRU ---
    {
        dev.fast_budget = SIZE_MAX;
        // Prewarm a never-drawn 16 KiB texture.
        auto* go_pw = new GameObject();
        go_pw->scene_handle = 50;
        go_pw->add_component(new Transform(), false);
        auto* sr_pw = new SpriteRenderer();
        go_pw->add_component(sr_pw, false);
        Texture2D* tex_prewarm = make_runtime_tex(64, 64, "unused_prewarm", false);  // 16 KiB
        auto* sp_pw = new Sprite();
        sp_pw->texture = tex_prewarm;
        sr_pw->sprite = sp_pw;
        const ScenePrewarmStats pw = prewarm_scene_textures(50);
        expect(pw.textures_uploaded == 1 && tex_prewarm->tex != nullptr, "T2: never-drawn prewarm uploaded");

        // Allocate and release an idle temporary RenderTexture (16 KiB).
        RenderTexture* temp_rt = get_temporary(64, 64, fmt::R8G8B8A8_UNorm, fmt::None, 1, 1, 0, 2, 1);
        expect(temp_rt && temp_rt->create(), "T2: temp RT created");
        release_temporary(temp_rt);
        expect(temp_rt->created() && !temp_rt->temporary_in_use, "T2: temp RT sits idle in pool");

        // Reclaim 16 KiB -> must evict ONLY the never-drawn prewarmed texture.
        const size_t r_pw = gfx::reclaim_memory(16 * 1024);
        expect(r_pw == 16 * 1024, "T2: first reclaim satisfied by prewarm texture");
        expect(tex_prewarm->tex == nullptr, "T2: never-drawn prewarm evicted first");
        expect(temp_rt->created(), "T2: idle temp RT preserved when prewarm covered request");
        expect(cold_texture_reclaim_stats().evictions == 0, "T2: cold LRU not invoked when prewarm sufficed");

        // Reclaim another 16 KiB -> must release ONLY the idle temp RT.
        const size_t r_rt = gfx::reclaim_memory(16 * 1024);
        expect(r_rt >= 16 * 1024, "T2: second reclaim satisfied by idle temp RT");
        expect(!temp_rt->created(), "T2: idle temp RT released before cold LRU");
        expect(cold_texture_reclaim_stats().evictions == 0, "T2: cold LRU not invoked when temp RT sufficed");
        expect(tex_old_big->tex != nullptr, "T2: cold texture still resident");
    }

    // --- Test 3: Cold LRU triggers under CDRAM exhaustion, evicts oldest (+ largest tie-break), ---
    // ---         stops once needed_bytes covered, clears stale device bindings, avoids spill!    ---
    {
        // Cap CDRAM at current fast_used so uploading tex_trigger (16 KiB) requires reclaiming 16 KiB.
        dev.fast_budget = dev.fast_used;
        const int spills_before = dev.spill_count;
        dev.reclaim_calls = 0;

        gfx::Texture* trig_gpu = tex_trigger->gpu();
        expect(trig_gpu != nullptr && dev.texture_in_fast_memory(trig_gpu),
               "T3: triggering allocation succeeds in CDRAM after cold-LRU reclaim");
        expect(dev.spill_count == spills_before, "T3: zero LPDDR spills after cold-LRU reclaim");
        expect(dev.reclaim_calls == 1, "T3: reclaim_memory called once");

        // old_big (frame 10, 16 KiB) MUST be evicted before old_small (frame 10, 4 KiB) and mid_tex (frame 30).
        expect(tex_old_big->tex == nullptr && tex_old_big->dirty && !tex_old_big->source_loaded &&
                   tex_old_big->cold_evicted && tex_old_big->last_used_frame == 0,
               "T3: oldest+largest cold texture (old_big) evicted and reset cleanly");
        expect(!dev.texture_bound(old_big_ptr), "T3: stale device texture slot unbound on eviction (no dangling ptr)");
        expect(tex_old_small->tex != nullptr, "T3: stopped once needed_bytes covered (old_small kept)");
        expect(tex_mid->tex != nullptr, "T3: mid_tex kept");
        expect(tex_recent->tex != nullptr, "T3: recent_tex kept");
        const ColdTextureReclaimStats st = cold_texture_reclaim_stats();
        expect(st.evictions == 1 && st.bytes_reclaimed == 16 * 1024, "T3: telemetry recorded 1 eviction / 16 KiB");
    }

    // --- Test 4: Next pressure evicts old_small (4 KiB, f10) then mid_tex (16 KiB, f30), ---
    // ---         skipping recent, readable, runtime, LoadImage, mutated, RT, slow, and in-flight ---
    {
        const size_t freed = gfx::reclaim_memory(0);  // drain all remaining eligible cold textures
        expect(freed == 4 * 1024 + 16 * 1024, "T4: drained exactly old_small (4 KiB) + mid_tex (16 KiB)");
        expect(tex_old_small->tex == nullptr && tex_old_small->cold_evicted, "T4: old_small evicted");
        expect(tex_mid->tex == nullptr && tex_mid->cold_evicted, "T4: mid_tex evicted");

        // Every ineligible texture MUST still be resident!
        expect(tex_recent->tex != nullptr, "T4: recent texture (< 120 idle frames) skipped");
        expect(tex_readable->tex != nullptr, "T4: readable serialized texture skipped");
        expect(tex_runtime->tex != nullptr, "T4: runtime new Texture2D skipped");
        expect(tex_loadimg->tex != nullptr, "T4: LoadImage texture skipped");
        expect(tex_mutated->tex != nullptr, "T4: script-mutated texture skipped");
        expect(scene_rt->created() && scene_rt->color != nullptr, "T4: RenderTexture skipped");
        expect(tex_slow->tex != nullptr, "T4: slow-memory (LPDDR) texture skipped");
        expect(tex_inflight->tex != nullptr, "T4: GPU-fence-in-flight texture skipped (GPU sync safety)");
        expect(tex_trigger->tex != nullptr, "T4: current-frame texture skipped");
    }

    // --- Test 5: Transparent reload via real render_frame() restores exact pixels & increments telemetry ---
    {
        dev.fast_budget = SIZE_MAX;
        dev.saw_dangling_bind = false;
        dev.draw_calls = 0;

        Shader* sh = make_simple_shader(dev);
        auto* mat = new Material();
        mat->shader = sh;
        mat->props.set_texture(property_id("_MainTex"), tex_old_big);

        auto* mesh = new Mesh();
        const float verts[9] = {0, 0, 0, 1, 0, 0, 0, 1, 0};
        const uint32_t idxs[3] = {0, 1, 2};
        mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(verts), 3, false);
        mesh->set_indices(0, 0, idxs, 3, false, 0);

        auto* cam_go = new GameObject();
        cam_go->add_component(new Transform(), false);
        auto* cam = new Camera();
        cam_go->add_component(cam, false);
        cam->orthographic = true;

        queue_mesh(mesh, 0, Matrix4::identity(), mat, 0, cam, nullptr);
        CameraHooks no_hooks;
        render_frame({cam}, no_hooks, "cold-reload");

        expect(!dev.saw_dangling_bind, "T5: zero dangling gfx::Texture* binds during reload draw");
        expect(dev.draw_calls >= 1, "T5: draw submitted after transparent reload");
        expect(tex_old_big->tex != nullptr && !tex_old_big->dirty && tex_old_big->source_loaded,
               "T5: old_big transparently reloaded from AssetDatabase");
        expect(!tex_old_big->cold_evicted && tex_old_big->last_used_frame > 0,
               "T5: cold_evicted cleared and last_used_frame updated on reload");
        const auto* reloaded_ft = static_cast<const FakeTex*>(tex_old_big->tex.get());
        expect(reloaded_ft->mip0 == px_old_big, "T5: reloaded mip 0 pixels match original asset bit-for-bit");
        const ColdTextureReclaimStats st = cold_texture_reclaim_stats();
        expect(st.reuploads == 1 && st.bytes_reuploaded == 16 * 1024,
               "T5: re-upload telemetry counted 1 reload / 16 KiB");
    }

    // --- Test 6: Boundary check on kIdleFrames + test hook override ---
    {
        set_cold_lru_idle_frames_for_test(10);
        // Drain any older reloadable textures from earlier tests first so only tex_switch is live.
        advance_frames(10);
        reclaim_cold_textures(0);
        expect(tex_switch->gpu() != nullptr, "T6: switch_asset uploaded");
        advance_frames(9);
        expect(reclaim_cold_textures(0) == 0, "T6: 9 idle frames (< 10) NOT evicted");
        expect(tex_switch->tex != nullptr, "T6: switch_asset kept at idle_frames - 1");
        advance_frames(1);
        // --- Test 7: RADICAL_CDRAM_LRU_EVICT=0 disables cold-LRU while keeping prewarm reclaim intact ---
        auto* go_pw2 = new GameObject();
        go_pw2->scene_handle = 51;
        go_pw2->add_component(new Transform(), false);
        auto* sr_pw2 = new SpriteRenderer();
        go_pw2->add_component(sr_pw2, false);
        Texture2D* tex_pw2 = make_runtime_tex(32, 32, "unused_prewarm_2", false);  // 4 KiB
        auto* sp_pw2 = new Sprite();
        sp_pw2->texture = tex_pw2;
        sr_pw2->sprite = sp_pw2;
        const ScenePrewarmStats pw2 = prewarm_scene_textures(51);
        expect(pw2.textures_uploaded == 1 && tex_pw2->tex != nullptr, "T7: prewarm texture uploaded");

        radical::test::set_env("RADICAL_CDRAM_LRU_EVICT", "0");
        const size_t r_off = gfx::reclaim_memory(0);
        expect(r_off == 4 * 1024, "T7: RADICAL_CDRAM_LRU_EVICT=0 still reclaims never-drawn prewarm");
        expect(tex_pw2->tex == nullptr, "T7: never-drawn prewarm evicted with switch off");
        expect(tex_switch->tex != nullptr, "T7: cold texture NOT evicted when RADICAL_CDRAM_LRU_EVICT=0");

        radical::test::set_env("RADICAL_CDRAM_LRU_EVICT", "1");
        const size_t r_on = gfx::reclaim_memory(16 * 1024);
        expect(r_on == 16 * 1024 && tex_switch->tex == nullptr,
               "T7: re-enabling RADICAL_CDRAM_LRU_EVICT=1 evicts cold texture at exact idle threshold");
        set_cold_lru_idle_frames_for_test(0);
    }

    // --- Test 8: Two-tier ReclaimMode (SoftProactive vs HardProactive vs Oom) ---
    // SoftProactive (16 MiB headroom) reclaims ONLY never-drawn prewarmed textures + genuinely idle
    // (>= kProactiveTempRtMinIdleFrames) temp RTs, NEVER invoking main/pack reclaim or cold-LRU eviction.
    // HardProactive (emergency floor) preserves recently active temp RTs while invoking main + cold-LRU.
    // Oom reclaims everything including same-frame idle pooled temp RTs.
    {
        dev.fast_budget = SIZE_MAX;
        set_cold_lru_idle_frames_for_test(10);
        // Drain any stale cold textures first, then re-upload tex_switch and age it past both
        // cold-LRU (10 frames) and kProactiveTempRtMinIdleFrames (60 frames).
        advance_frames(10);
        reclaim_cold_textures(0);
        reset_cold_texture_reclaim_stats_for_test();

        expect(tex_switch->gpu() != nullptr && tex_switch->tex != nullptr, "T8: cold candidate uploaded");

        // Create an idle temporary RT that will age past kProactiveTempRtMinIdleFrames (60 frames).
        RenderTexture* old_temp_rt = get_temporary(64, 64, fmt::R8G8B8A8_UNorm, fmt::None, 1, 1, 0, 2, 1);
        expect(old_temp_rt && old_temp_rt->create(), "T8: old idle temp RT created");
        release_temporary(old_temp_rt);

        advance_frames(int(kProactiveTempRtMinIdleFrames));

        // Create a distinct recently-active same-frame temporary RT (128x32 = 16 KiB so get_temporary
        // does not reuse old_temp_rt; must survive both SoftProactive and HardProactive).
        RenderTexture* fresh_temp_rt = get_temporary(128, 32, fmt::R8G8B8A8_UNorm, fmt::None, 1, 1, 0, 2, 1);
        expect(fresh_temp_rt && fresh_temp_rt != old_temp_rt && fresh_temp_rt->create(),
               "T8: fresh active temp RT created");
        release_temporary(fresh_temp_rt);

        // Prewarm a never-drawn texture (4 KiB).
        auto* go_pw3 = new GameObject();
        go_pw3->scene_handle = 52;
        go_pw3->add_component(new Transform(), false);
        auto* sr_pw3 = new SpriteRenderer();
        go_pw3->add_component(sr_pw3, false);
        Texture2D* tex_pw3 = make_runtime_tex(32, 32, "unused_prewarm_3", false);  // 4 KiB
        auto* sp_pw3 = new Sprite();
        sp_pw3->texture = tex_pw3;
        sr_pw3->sprite = sp_pw3;
        const ScenePrewarmStats pw3 = prewarm_scene_textures(52);
        expect(pw3.textures_uploaded == 1 && tex_pw3->tex != nullptr, "T8: never-drawn prewarm uploaded");

        int main_reclaim_calls = 0;
        gfx::set_reclaim_handler([&](size_t) -> size_t {
            main_reclaim_calls++;
            return 0;
        });

        // 8a. SoftProactive (and backwards-compatible proactive=true): reclaims unused prewarmed (4 KiB) +
        //     genuinely idle temp RT (16 KiB), NEVER touches fresh temp RT, main handler, or drawn cold texture!
        const size_t r_soft = gfx::reclaim_memory(0, gfx::ReclaimMode::SoftProactive);
        expect(r_soft == 4 * 1024 + 16 * 1024,
               "T8: SoftProactive reclaims exact never-drawn prewarm (4 KiB) + idle>=60 temp RT (16 KiB)");
        expect(tex_pw3->tex == nullptr, "T8: SoftProactive evicted never-drawn prewarm texture");
        expect(!old_temp_rt->created(), "T8: SoftProactive evicted idle>=60 temp RT");
        expect(fresh_temp_rt->created(), "T8: SoftProactive preserved fresh active temp RT");
        expect(main_reclaim_calls == 0, "T8: SoftProactive did NOT invoke main/texture-pack reclaim handler");
        expect(tex_switch->tex != nullptr && cold_texture_reclaim_stats().evictions == 0,
               "T8: SoftProactive NEVER evicted drawn cold-LRU texture");

        // Backwards-compatible bool overload (proactive=true) also maps to SoftProactive.
        expect(gfx::reclaim_memory(0, /*proactive=*/true) == 0 && main_reclaim_calls == 0 &&
                   tex_switch->tex != nullptr && fresh_temp_rt->created(),
               "T8: reclaim_memory(0, true) maps to SoftProactive (0 cold evictions, fresh RT preserved)");

        // 8b. HardProactive (emergency floor): preserves fresh temp RT, DOES invoke main + cold-LRU!
        const size_t r_hard = gfx::reclaim_memory(0, gfx::ReclaimMode::HardProactive);
        expect(r_hard == 16 * 1024, "T8: HardProactive reclaims drawn cold-LRU texture (16 KiB)");
        expect(main_reclaim_calls == 1, "T8: HardProactive invoked main reclaim handler");
        expect(tex_switch->tex == nullptr && cold_texture_reclaim_stats().evictions == 1,
               "T8: HardProactive evicted drawn cold-LRU texture under emergency pressure");
        expect(fresh_temp_rt->created(), "T8: HardProactive still preserved fresh active temp RT");

        // 8c. Oom: evicts the same-frame idle pooled temp RT immediately!
        const size_t r_oom = gfx::reclaim_memory(0, gfx::ReclaimMode::Oom);
        expect(r_oom >= 16 * 1024 && !fresh_temp_rt->created(),
               "T8: Oom reclaim immediately evicted same-frame idle temp RT");

        gfx::set_reclaim_handler(nullptr);
        set_cold_lru_idle_frames_for_test(0);
    }

    set_device_for_test(nullptr);
    std::printf("cdram_lru_eviction tests: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
