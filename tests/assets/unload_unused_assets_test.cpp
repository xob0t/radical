// Tests for Resources.UnloadUnusedAssets() and LoadSceneMode.Single automatic asset unloading:
// 1. Unreferenced persistent and runtime assets (Texture2D, Sprite, Material, Mesh, AnimationClip,
//    RuntimeAnimatorController, AudioClip, TextAsset, PhysicsMaterial2D, unused prefab GameObject trees) are unloaded,
//    releasing GPU textures and CPU backing buffers immediately (even inside nested managed::DispatchScope).
// 2. Native reachability protects assets referenced by live/inactive scene GameObjects, DontDestroyOnLoad objects,
//    SpriteRenderer/SpriteMask/SpriteShapeRenderer, Animator/Controller/AnimationClip (including resolved & already-loaded
//    PPtrs for scene-texture-prewarm compatibility), Tilemap, ParticleSystem/Renderer, MeshFilter, CanvasRenderer,
//    Camera, AudioSource, Collider2D, HideFlags.DontUnloadUnusedAsset, Shader, MonoScript, global shader properties,
//    MaterialPropertyBlocks, and standalone objects of currently loaded scenes.
// 3. Reloading unloaded assets from AssetDatabase after UnloadUnusedAssets() recreates fresh objects with byte-identical
//    data and GPU uploads, with no stale cache entries.
// 4. LoadSceneMode.Single triggers UnloadUnusedAssets() automatically; LoadSceneMode.Additive does not.
// 5. Managed GC weak-handle probing (managed::probe_wrappers_for_unload): collects wrappers with no managed roots,
//    preserves GC-surviving wrappers and their transitive native targets (even when the target's own wrapper was collected),
//    and conservatively keeps wrapped assets when GC is disabled.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "animation/animation.h"
#include "animation/data.h"
#include "animation/objects.h"
#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "assets/managed_fields.h"
#include "audio/audio.h"
#include "core/object.h"
#include "gfx/device.h"
#include "particles/particles.h"
#include "physics2d/physics2d.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/formats.h"
#include "render/lighting.h"
#include "render/lightmap.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "render/sprite.h"
#include "render/tilemap.h"
#include "render/ui.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"
#include "test_assert.h"
#include "test_env.h"
#include "test_runner.h"

namespace {

using namespace radical;
namespace fs = std::filesystem;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

// --- Mock GPU device tracking live GPU texture allocations ----------------------------------------

class MockTexture final : public gfx::Texture {
public:
    int* live_counter = nullptr;
    std::vector<uint8_t> mip0;
    explicit MockTexture(int* c) : live_counter(c) {
        if (live_counter) (*live_counter)++;
    }
    ~MockTexture() override {
        if (live_counter) (*live_counter)--;
    }
};

class MockDevice final : public gfx::Device {
public:
    int live_textures = 0;
    int create_calls = 0;

    int max_texture_side() const override { return 4096; }
    bool texture_supported(const gfx::TextureDesc&) const override { return true; }
    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& desc, const void* data, size_t) override {
        create_calls++;
        auto t = std::make_unique<MockTexture>(&live_textures);
        t->desc = desc;
        if (data) update_texture(t.get(), 0, data, 0);
        return t;
    }
    void update_texture(gfx::Texture* t, int mip, const void* data, size_t) override {
        auto* mt = static_cast<MockTexture*>(t);
        if (!mt || mip != 0 || !data) return;
        const size_t n = gfx::image_size(mt->desc.format, mt->desc.width, mt->desc.height);
        const auto* p = static_cast<const uint8_t*>(data);
        mt->mip0.assign(p, p + n);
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

// --- Synthetic SerializedFile / RTTS builder for disk reload test --------------------------------

void push_le16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(uint8_t(v));
    b.push_back(uint8_t(v >> 8));
}
void push_le32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; i++) b.push_back(uint8_t(v >> (8 * i)));
}
void push_le64(std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 0; i < 8; i++) b.push_back(uint8_t(v >> (8 * i)));
}
void push_be32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 3; i >= 0; i--) b.push_back(uint8_t(v >> (8 * i)));
}
void push_be64(std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 7; i >= 0; i--) b.push_back(uint8_t(v >> (8 * i)));
}
void push_rtts_str(std::vector<uint8_t>& b, const std::string& s) {
    push_le32(b, uint32_t(s.size()));
    b.insert(b.end(), s.begin(), s.end());
}
void push_unity_str(std::vector<uint8_t>& b, const std::string& s) {
    push_le32(b, uint32_t(s.size()));
    b.insert(b.end(), s.begin(), s.end());
    while (b.size() % 4) b.push_back(0);
}

struct NodeSpec {
    uint8_t level;
    const char* type;
    const char* name;
    int32_t byte_size;
    uint32_t meta_flag;
};

std::vector<uint8_t> build_schema() {
    constexpr uint32_t kAlign = 0x4000u;
    const std::vector<NodeSpec> tex_nodes = {
        {0, "Texture2D", "Base", -1, 0},
        {1, "string", "m_Name", -1, 0},
        {2, "Array", "Array", -1, kAlign},
        {3, "int", "size", 4, 0},
        {3, "char", "data", 1, 0},
        {1, "int", "m_Width", 4, 0},
        {1, "int", "m_Height", 4, 0},
        {1, "int", "m_CompleteImageSize", 4, 0},
        {1, "int", "m_TextureFormat", 4, 0},
        {1, "int", "m_MipCount", 4, 0},
        {1, "bool", "m_IsReadable", 1, kAlign},
        {1, "TypelessData", "image data", -1, 0},
        {2, "int", "size", 4, 0},
        {2, "UInt8", "data", 1, 0},
        {1, "StreamingInfo", "m_StreamData", -1, 0},
        {2, "UInt64", "offset", 8, 0},
        {2, "unsigned int", "size", 4, 0},
        {2, "string", "path", -1, 0},
        {3, "Array", "Array", -1, kAlign},
        {4, "int", "size", 4, 0},
        {4, "char", "data", 1, 0},
    };
    const std::vector<NodeSpec> renderer_nodes = {
        {0, "MeshRenderer", "Base", 20, 0},
        {1, "UInt16", "m_LightmapIndex", 2, 0},
        {1, "UInt16", "m_LightmapIndexDynamic", 2, 0},
        {1, "Vector4f", "m_LightmapTilingOffset", 16, 0},
        {2, "float", "x", 4, 0}, {2, "float", "y", 4, 0},
        {2, "float", "z", 4, 0}, {2, "float", "w", 4, 0},
    };
    std::vector<NodeSpec> lightmap_nodes = {
        {0, "LightmapSettings", "Base", -1, 0},
        {1, "vector", "m_Lightmaps", -1, 0},
        {2, "Array", "Array", -1, 0},
        {3, "int", "size", 4, 0},
        {3, "LightmapData", "data", 36, 0},
    };
    for (const char* name : {"m_Lightmap", "m_DirLightmap", "m_ShadowMask"}) {
        lightmap_nodes.push_back({4, "PPtr<Texture2D>", name, 12, 0});
        lightmap_nodes.push_back({5, "int", "m_FileID", 4, 0});
        lightmap_nodes.push_back({5, "SInt64", "m_PathID", 8, 0});
    }
    lightmap_nodes.push_back({1, "int", "m_LightmapsMode", 4, 0});
    const std::vector<NodeSpec> text_nodes = {
        {0, "TextAsset", "Base", -1, 0},
        {1, "string", "m_Name", -1, 0},
        {2, "Array", "Array", -1, kAlign},
        {3, "int", "size", 4, 0},
        {3, "char", "data", 1, 0},
        {1, "string", "m_Script", -1, 0},
        {2, "Array", "Array", -1, kAlign},
        {3, "int", "size", 4, 0},
        {3, "char", "data", 1, 0},
    };
    const std::vector<NodeSpec> bs_nodes = {
        {0, "BuildSettings", "Base", -1, 0},
        {1, "vector", "scenes", -1, 0},
        {2, "Array", "Array", -1, 0},
        {3, "int", "size", 4, 0},
        {3, "string", "data", -1, 0},
        {4, "Array", "Array", -1, kAlign},
        {5, "int", "size", 4, 0},
        {5, "char", "data", 1, 0},
    };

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
    struct ClassDef {
        int32_t id;
        const char* name;
        const std::vector<NodeSpec>* nodes;
    };
    const ClassDef classes[] = {
        {23, "MeshRenderer", &renderer_nodes},
        {28, "Texture2D", &tex_nodes},
        {157, "LightmapSettings", &lightmap_nodes},
        {49, "TextAsset", &text_nodes},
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
    push_rtts_str(out, "synthetic unload_unused_assets schema");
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
        if (o.class_id == 114) {
            for (int i = 0; i < 16; i++) meta.push_back(0);
        }
        for (int i = 0; i < 16; i++) meta.push_back(0);
    }
    push_le32(meta, uint32_t(objs.size()));
    while (meta.size() % 4) meta.push_back(0);

    std::vector<uint8_t> data;
    std::vector<uint64_t> offsets;
    for (const auto& o : objs) {
        while (data.size() % 8) data.push_back(0);
        offsets.push_back(data.size());
        data.insert(data.end(), o.payload.begin(), o.payload.end());
    }
    for (size_t i = 0; i < objs.size(); i++) {
        push_le64(meta, uint64_t(objs[i].path_id));
        push_le64(meta, offsets[i]);
        push_le32(meta, uint32_t(objs[i].payload.size()));
        push_le32(meta, uint32_t(i));
    }
    push_le32(meta, 0);
    push_le32(meta, 0);
    push_le32(meta, 0);
    meta.push_back(0);

    const uint64_t header_size = 48;
    const uint64_t data_offset = (header_size + meta.size() + 15) & ~uint64_t(15);
    const uint64_t file_size = data_offset + data.size();

    std::vector<uint8_t> out;
    push_be32(out, 0);
    push_be32(out, 0);
    push_be32(out, 22);
    push_be32(out, 0);
    out.push_back(0);
    out.push_back(0);
    out.push_back(0);
    out.push_back(0);
    push_be32(out, uint32_t(meta.size()));
    push_be64(out, file_size);
    push_be64(out, data_offset);
    push_be64(out, 0);
    out.insert(out.end(), meta.begin(), meta.end());
    out.resize(size_t(data_offset), 0);
    out.insert(out.end(), data.begin(), data.end());
    return out;
}

std::vector<uint8_t> make_texture2d_payload(const std::string& name, int w, int h, const std::vector<uint8_t>& rgba,
                                            bool readable = false) {
    std::vector<uint8_t> p;
    push_unity_str(p, name);
    push_le32(p, uint32_t(w));
    push_le32(p, uint32_t(h));
    push_le32(p, uint32_t(rgba.size()));
    push_le32(p, uint32_t(render::fmt::tex::RGBA32));
    push_le32(p, 1);
    p.push_back(readable ? 1 : 0);
    while (p.size() % 4) p.push_back(0);
    push_le32(p, uint32_t(rgba.size()));
    p.insert(p.end(), rgba.begin(), rgba.end());
    push_le64(p, 0);
    push_le32(p, 0);
    push_unity_str(p, "");
    return p;
}

std::vector<uint8_t> make_text_payload(const std::string& name, const std::string& text) {
    std::vector<uint8_t> p;
    push_unity_str(p, name);
    push_unity_str(p, text);
    return p;
}

void write_bytes(const fs::path& p, const std::vector<uint8_t>& bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
}

// --- Mock managed GC for probing weak handles ----------------------------------------------------

struct MockManagedObj {
    intptr_t cached_ptr = 0;  // offset 0 matches default g_cached_ptr_offset == 0 when managed::init() isn't run
    int sentinel = 0;         // simulates runtime-mutated C# state on a MonoBehaviour wrapper
};

struct MockHandle {
    Il2CppObject* target = nullptr;
    bool weak = false;
    bool freed = false;
};

struct MockGcState {
    std::unordered_set<Il2CppObject*> managed_roots;
    std::vector<void**> fixed_blocks;
    std::vector<size_t> fixed_counts;
    std::vector<std::unique_ptr<MockHandle>> handles;
    bool gc_disabled = false;
    int collect_calls = 0;

    void reset() {
        managed_roots.clear();
        handles.clear();
        gc_disabled = false;
        collect_calls = 0;
    }

    bool is_strongly_rooted(Il2CppObject* obj) const {
        if (!obj) return false;
        if (managed_roots.count(obj)) return true;
        for (size_t b = 0; b < fixed_blocks.size(); b++) {
            for (size_t i = 0; i < fixed_counts[b]; i++) {
                if (fixed_blocks[b][i] == obj) return true;
            }
        }
        for (const auto& h : handles) {
            if (!h->freed && !h->weak && h->target == obj) return true;
        }
        return false;
    }

    void collect() {
        collect_calls++;
        for (auto& h : handles) {
            if (!h->freed && h->weak && h->target && !is_strongly_rooted(h->target)) {
                h->target = nullptr;
            }
        }
    }
} g_mock_gc;

void* mock_alloc_fixed(size_t sz) {
    void* p = std::calloc(1, sz);
    g_mock_gc.fixed_blocks.push_back(static_cast<void**>(p));
    g_mock_gc.fixed_counts.push_back(sz / sizeof(void*));
    return p;
}
void mock_wbarrier(Il2CppObject*, void** slot, void* val) { *slot = val; }
Il2CppClass* mock_obj_class(Il2CppObject*) { return nullptr; }
Il2CppGCHandle mock_gchandle_new(Il2CppObject* obj, bool) {
    auto h = std::make_unique<MockHandle>();
    h->target = obj;
    h->weak = false;
    void* raw = h.get();
    g_mock_gc.handles.push_back(std::move(h));
    return raw;
}
Il2CppGCHandle mock_gchandle_new_weakref(Il2CppObject* obj, bool) {
    auto h = std::make_unique<MockHandle>();
    h->target = obj;
    h->weak = true;
    void* raw = h.get();
    g_mock_gc.handles.push_back(std::move(h));
    return raw;
}
Il2CppObject* mock_gchandle_get_target(Il2CppGCHandle h) {
    auto* mh = static_cast<MockHandle*>(h);
    return (mh && !mh->freed) ? mh->target : nullptr;
}
void mock_gchandle_free(Il2CppGCHandle h) {
    if (auto* mh = static_cast<MockHandle*>(h)) {
        mh->freed = true;
        mh->target = nullptr;
    }
}
void mock_gc_collect(int) { g_mock_gc.collect(); }
bool mock_gc_is_disabled() { return g_mock_gc.gc_disabled; }
bool mock_gc_is_incremental() { return false; }

GameObject* make_go(const char* name, bool persistent = false) {
    auto* go = new GameObject();
    go->name = name;
    go->persistent_asset = persistent;
    auto* tr = new Transform();
    tr->persistent_asset = persistent;
    go->add_component(tr);
    return go;
}

}  // namespace

RADICAL_TEST_MAIN() {
    MockDevice dev;
    render::set_device_for_test(&dev);

    // 1. Unreferenced assets of every type are unloaded and immediately release GPU/CPU memory.
    {
        auto* tex = new render::Texture2D();
        tex->persistent_asset = true;
        tex->reinitialize(8, 8, false, 0xff112233u);
        expect(tex->gpu() != nullptr && dev.live_textures == 1, "unused Texture2D uploads a GPU texture");
        const int32_t tex_id = tex->instance_id;

        auto* sp = new render::Sprite();
        sp->persistent_asset = true;
        sp->texture = tex;
        sp->build_fallback_quad();
        const int32_t sp_id = sp->instance_id;

        auto* mat = new render::Material();
        mat->persistent_asset = true;
        mat->props.set_texture(render::property_id("_MainTex"), tex);
        const int32_t mat_id = mat->instance_id;

        auto* mesh = new render::Mesh();
        mesh->persistent_asset = true;
        const float verts[9] = {0, 0, 0, 1, 0, 0, 0, 1, 0};
        mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(verts), 3, true);
        const int32_t mesh_id = mesh->instance_id;

        auto* clip = new AnimationClip();
        clip->persistent_asset = true;
        clip->data = std::make_shared<anim::ClipData>();
        const int32_t clip_id = clip->instance_id;

        auto* ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
        ctrl->persistent_asset = true;
        ctrl->clips.push_back(clip);
        const int32_t ctrl_id = ctrl->instance_id;

        auto* audio_clip = new AudioClip();
        audio_clip->persistent_asset = true;
        const int32_t audio_id = audio_clip->instance_id;

        auto* txt = new TextAsset();
        txt->persistent_asset = true;
        txt->bytes = "unused text asset payload";
        const int32_t txt_id = txt->instance_id;

        auto* pmat = new physics2d::PhysicsMaterial2D();
        pmat->persistent_asset = true;
        const int32_t pmat_id = pmat->instance_id;

        GameObject* dead_prefab = make_go("UnusedEnemyPrefab", true);
        auto* dead_sr = new render::SpriteRenderer();
        dead_sr->persistent_asset = true;
        dead_sr->sprite = sp;
        dead_prefab->add_component(dead_sr);
        const int32_t prefab_id = dead_prefab->instance_id;
        const int32_t prefab_sr_id = dead_sr->instance_id;

        const player::UnloadUnusedAssetsStats st = player::unload_unused_assets("test-basic");
        expect(dev.live_textures == 0, "unused Texture2D GPU texture is freed by UnloadUnusedAssets");
        expect(!find_object(tex_id) && !find_object(sp_id) && !find_object(mat_id) && !find_object(mesh_id),
               "unused Texture2D, Sprite, Material, Mesh are unloaded");
        expect(!find_object(clip_id) && !find_object(ctrl_id) && !find_object(audio_id) && !find_object(txt_id) &&
                   !find_object(pmat_id),
               "unused AnimationClip, Controller, AudioClip, TextAsset, PhysicsMaterial2D are unloaded");
        expect(!find_object(prefab_id) && !find_object(prefab_sr_id),
               "unused persistent prefab GameObject and its components are unloaded");
        expect(st.textures >= 1 && st.sprites >= 1 && st.materials >= 1 && st.meshes >= 1 && st.animation_clips >= 2 &&
                   st.audio_clips >= 1 && st.prefabs >= 1,
               "UnloadUnusedAssetsStats counts unloaded assets by category");
    }

    // 2. Immediate GPU/CPU release even while managed::dispatch_depth() > 0 (before frame-end flush_graveyard).
    {
        auto* nested_tex = new render::Texture2D();
        nested_tex->persistent_asset = true;
        nested_tex->reinitialize(16, 16, false, 0xff445566u);
        expect(nested_tex->gpu() != nullptr && dev.live_textures == 1, "nested Texture2D uploads GPU texture");
        {
            managed::DispatchScope in_script;
            player::unload_unused_assets("test-nested");
            expect(dev.live_textures == 0 && nested_tex->pixels.empty() && nested_tex->is_destroyed(),
                   "GPU texture and CPU pixels are released immediately inside DispatchScope before graveyard flush");
            expect(graveyard_size() > 0, "object shell stays in graveyard until top-level safe point");
        }
        flush_graveyard();
        expect(graveyard_size() == 0, "graveyard flushes cleanly after DispatchScope");
    }

    // 3. Comprehensive native reachability (live & inactive scene GOs, DDOL, prewarmed clip sprites,
    //    Tilemap, ParticleSystem, CanvasRenderer, Camera, AudioSource, Collider2D, HideFlags, Shader, globals).
    {
        const int32_t s_live = player::add_empty_scene_for_test("LiveScene");
        GameObject* root = make_go("LiveRoot", false);
        root->scene_handle = s_live;
        root->set_active_self(false);  // inactive scene objects MUST still keep their assets alive!

        // SpriteRenderer -> Sprite -> Texture2D (main + alpha + secondary) + Material -> Texture2D + PropertyBlock tex
        auto* sr_tex = new render::Texture2D();
        sr_tex->persistent_asset = true;
        auto* sr_alpha = new render::Texture2D();
        sr_alpha->persistent_asset = true;
        auto* sr_sec = new render::Texture2D();
        sr_sec->persistent_asset = true;
        auto* sr_mat_tex = new render::Texture2D();
        sr_mat_tex->persistent_asset = true;
        auto* sr_pb_tex = new render::Texture2D();
        sr_pb_tex->persistent_asset = true;
        auto* sr_idx_pb_tex = new render::Texture2D();
        sr_idx_pb_tex->persistent_asset = true;
        auto* sr_mat = new render::Material();
        sr_mat->persistent_asset = true;
        sr_mat->props.set_texture(render::property_id("_MainTex"), sr_mat_tex);
        auto* sr_sp = new render::Sprite();
        sr_sp->persistent_asset = true;
        sr_sp->texture = sr_tex;
        sr_sp->alpha_texture = sr_alpha;
        sr_sp->secondary_textures.push_back({"_MaskTex", sr_sec});
        auto* sr = new render::SpriteRenderer();
        sr->sprite = sr_sp;
        sr->push_shared_material(sr_mat);
        sr->edit_property_block().set_texture(render::property_id("_OverrideTex"), sr_pb_tex);
        sr->edit_property_block_for_material(0).set_texture(render::property_id("_SubOverrideTex"), sr_idx_pb_tex);
        root->add_component(sr);

        // Animator -> OverrideController -> BaseController -> AnimationClip -> resolved pptr Sprite -> Texture2D
        auto* anim_tex = new render::Texture2D();
        anim_tex->persistent_asset = true;
        auto* anim_sp = new render::Sprite();
        anim_sp->persistent_asset = true;
        anim_sp->texture = anim_tex;
        auto* anim_clip = new AnimationClip();
        anim_clip->persistent_asset = true;
        auto clip_data = std::make_shared<anim::ClipData>();
        clip_data->pptrs.push_back({0, 1});
        clip_data->pptr_ids.push_back(anim_sp->instance_id);
        clip_data->pptr_resolved.push_back(1);
        anim_clip->data = clip_data;
        auto* base_ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
        base_ctrl->persistent_asset = true;
        base_ctrl->clips.push_back(anim_clip);
        auto* ov_ctrl = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
        ov_ctrl->persistent_asset = true;
        ov_ctrl->base_controller = base_ctrl;
        auto* animator = new Animator();
        animator->controller = ov_ctrl;
        root->add_component(animator);

        // Tilemap -> sprite + anim sprite + object_to_instantiate prefab -> Texture2D
        auto* tm_tex = new render::Texture2D();
        tm_tex->persistent_asset = true;
        auto* tm_sp = new render::Sprite();
        tm_sp->persistent_asset = true;
        tm_sp->texture = tm_tex;
        auto* tm_prefab_tex = new render::Texture2D();
        tm_prefab_tex->persistent_asset = true;
        auto* tm_prefab_sp = new render::Sprite();
        tm_prefab_sp->persistent_asset = true;
        tm_prefab_sp->texture = tm_prefab_tex;
        GameObject* tm_prefab = make_go("TilePrefab", true);
        auto* tm_prefab_sr = new render::SpriteRenderer();
        tm_prefab_sr->persistent_asset = true;
        tm_prefab_sr->sprite = tm_prefab_sp;
        tm_prefab->add_component(tm_prefab_sr);
        auto* tilemap = new render::Tilemap();
        tilemap->sprites.push_back(tm_sp);
        tilemap->objects_to_instantiate.push_back(tm_prefab->instance_id);
        root->add_component(tilemap);

        // ParticleSystem -> texture_sheet sprite + shape texture, ParticleSystemRenderer -> mesh
        auto* ps_tex = new render::Texture2D();
        ps_tex->persistent_asset = true;
        auto* ps_sp = new render::Sprite();
        ps_sp->persistent_asset = true;
        ps_sp->texture = ps_tex;
        auto* ps_mesh = new render::Mesh();
        ps_mesh->persistent_asset = true;
        auto* ps = new particles::ParticleSystem();
        ps->edit().texture_sheet.ensure().sprite_ids.push_back(ps_sp->instance_id);
        auto* psr = new particles::ParticleSystemRenderer();
        psr->mesh_id = ps_mesh->instance_id;
        root->add_component(ps);
        root->add_component(psr);

        // CanvasRenderer -> texture + material + mesh
        auto* ui_tex = new render::Texture2D();
        ui_tex->persistent_asset = true;
        auto* ui_mat = new render::Material();
        ui_mat->persistent_asset = true;
        auto* ui_mesh = new render::Mesh();
        ui_mesh->persistent_asset = true;
        auto* cr = new render::CanvasRenderer();
        cr->ensure_data().texture = ui_tex;
        cr->ensure_data().materials.push_back(ui_mat);
        cr->ensure_data().source_mesh = ui_mesh;
        root->add_component(cr);

        // Collider2D -> PhysicsMaterial2D
        auto* kept_pmat = new physics2d::PhysicsMaterial2D();
        kept_pmat->persistent_asset = true;
        auto* col = new physics2d::Collider2D(ClassID::BoxCollider2D);
        col->material_id = kept_pmat->instance_id;
        root->add_component(col);

        // HideFlags.DontUnloadUnusedAsset, Shader, MonoScript, global shader property, MaterialPropertyBlock
        auto* flagged_tex = new render::Texture2D();
        flagged_tex->persistent_asset = true;
        flagged_tex->hide_flags = 32;  // DontUnloadUnusedAsset
        auto* kept_shader = new render::Shader();
        kept_shader->persistent_asset = true;
        auto* kept_script = new MonoScript();
        kept_script->persistent_asset = true;
        auto* global_tex = new render::Texture2D();
        global_tex->persistent_asset = true;
        const int32_t global_prop = render::property_id("_UnloadTestGlobalTex");
        render::global_properties().set_texture(global_prop, global_tex);
        auto* mpb_tex = new render::Texture2D();
        mpb_tex->persistent_asset = true;
        render::MaterialPropertyBlock* mpb = render::create_property_block_for_test();
        mpb->props.set_texture(render::property_id("_MainTex"), mpb_tex);

        // Loaded scene standalone stays kept while its scene is loaded.
        auto* scene_standalone = new render::Texture2D();
        scene_standalone->from_scene_file = true;
        auto* settings = new render::RenderSettings();
        settings->from_scene_file = true;
        auto* sky = new render::Material();
        auto* sky_tex = new render::Texture2D();
        sky->persistent_asset = sky_tex->persistent_asset = true;
        sky->props.set_texture(render::property_id("_MainTex"), sky_tex);
        const int32_t sky_id = sky->instance_id, sky_tex_id = sky_tex->instance_id;
        settings->skybox_id = sky_id;
        const int32_t s_standalone = player::add_empty_scene_for_test("StandaloneScene", {scene_standalone, settings});

        // Unreferenced control asset MUST be unloaded.
        auto* unreferenced = new render::Texture2D();
        unreferenced->persistent_asset = true;
        const int32_t unref_id = unreferenced->instance_id;

        player::unload_unused_assets("test-reachability");
        expect(find_object(unref_id) == nullptr, "unreferenced sibling texture is unloaded");
        expect(settings->skybox() == sky && find_object(sky_tex_id) == sky_tex,
               "loaded RenderSettings keep the skybox material and its texture alive");
        auto* replacement = new render::Material();
        settings->skybox_id = replacement->instance_id;
        retire_object(replacement);
        flush_graveyard();
        expect(!settings->skybox(), "destroyed skybox resolves to null after the graveyard is flushed");
        settings->skybox_id = sky_id;
        expect(!sr_tex->is_destroyed() && !sr_alpha->is_destroyed() && !sr_sec->is_destroyed() &&
                   !sr_mat_tex->is_destroyed() && !sr_pb_tex->is_destroyed() && !sr_idx_pb_tex->is_destroyed() &&
                   !sr_mat->is_destroyed() && !sr_sp->is_destroyed(),
               "inactive scene SpriteRenderer keeps its Sprite, Textures, Material, global and per-material PropertyBlock textures");
        expect(!anim_tex->is_destroyed() && !anim_sp->is_destroyed() && !anim_clip->is_destroyed() &&
                   !base_ctrl->is_destroyed() && !ov_ctrl->is_destroyed(),
               "Animator keeps OverrideController, BaseController, AnimationClip, and resolved PPtr Sprite/Texture");
        expect(!tm_tex->is_destroyed() && !tm_sp->is_destroyed() && !tm_prefab->is_destroyed() &&
                   !tm_prefab_tex->is_destroyed(),
               "Tilemap keeps its sprites and objects_to_instantiate prefab hierarchy");
        expect(!ps_tex->is_destroyed() && !ps_sp->is_destroyed() && !ps_mesh->is_destroyed(),
               "ParticleSystem and ParticleSystemRenderer keep their sheet sprites and mesh");
        expect(!ui_tex->is_destroyed() && !ui_mat->is_destroyed() && !ui_mesh->is_destroyed(),
               "CanvasRenderer keeps its texture, material and source_mesh");
        expect(!kept_pmat->is_destroyed(), "Collider2D keeps its PhysicsMaterial2D");
        expect(!flagged_tex->is_destroyed() && !kept_shader->is_destroyed() && !kept_script->is_destroyed() &&
                   !global_tex->is_destroyed() && !mpb_tex->is_destroyed() && !scene_standalone->is_destroyed(),
               "DontUnloadUnusedAsset, Shader, MonoScript, global shader props, MPB, and loaded scene standalone stay alive");

        // Cleanup scene + globals and verify everything unloads cleanly afterwards.
        render::global_properties().erase(global_prop);
        render::destroy_property_block_for_test(mpb);
        flagged_tex->hide_flags = 0;
        const int32_t sr_tex_id = sr_tex->instance_id;
        const int32_t sr_idx_pb_tex_id = sr_idx_pb_tex->instance_id;
        const int32_t anim_tex_id = anim_tex->instance_id;
        const int32_t tm_prefab_tex_id = tm_prefab_tex->instance_id;
        const int32_t standalone_id = scene_standalone->instance_id;
        player::unload_scene_runtime(s_standalone);
        player::unload_scene_runtime(s_live);
        player::unload_unused_assets("test-after-scene-unload");
        expect(!find_object(sky_id) && !find_object(sky_tex_id), "scene unload releases the skybox and its texture");
        expect(!find_object(sr_tex_id) && !find_object(sr_idx_pb_tex_id) && !find_object(anim_tex_id) &&
                   !find_object(tm_prefab_tex_id) && !find_object(standalone_id),
               "after unloading the scenes, previously referenced assets are unloaded");
        expect(!kept_shader->is_destroyed() && !kept_script->is_destroyed(),
               "Shader and MonoScript remain alive even after all scenes unload");
        retire_object(kept_shader);
        retire_object(kept_script);
        flush_graveyard();
    }

    // 4. Reloading from AssetDatabase after UnloadUnusedAssets() recreates fresh assets with identical pixels/text.
    {
        radical::test::TempDir tmp("radical_unload_unused_assets_test_");
        const fs::path root = tmp.path();
        const fs::path data_dir = root / "data";
        const fs::path schema_dir = root / "schemas";

        std::vector<uint8_t> rgba(4 * 4 * 4);
        for (size_t i = 0; i < rgba.size(); i++) rgba[i] = uint8_t((i * 37 + 11) & 0xff);
        const std::string text_body = "hello after reload";

        std::vector<uint8_t> bs_payload;
        push_le32(bs_payload, 1);
        push_unity_str(bs_payload, "Assets/Scene0.unity");

        write_bytes(schema_dir / "6000.3.23f1.bin", build_schema());
        write_bytes(data_dir / "globalgamemanagers", build_serialized_file({{1, 141, bs_payload}}));
        write_bytes(data_dir / "sharedassets0.assets",
                    build_serialized_file({
                        {100, 28, make_texture2d_payload("ReloadableTex", 4, 4, rgba)},
                        {101, 28, make_texture2d_payload("ReadableTex", 4, 4, rgba, true)},
                        {200, 49, make_text_payload("ReloadableTxt", text_body)},
                        {221, 221, {}},  // AnimatorOverrideController PPtr target
                        {300, 1, {}},    // serialized prefab GameObject handle for Test 7
                        {301, 114, {}},  // serialized prefab MonoBehaviour handle for Test 7
                        {302, 114, {}},  // serialized MonoBehaviour handle for kLoadingSentinel test
                    }));

        expect(assets::open(data_dir.string(), schema_dir.string()), "assets::open synthetic data succeeds");
        serialize::SerializedFile* sf = assets::db().file("sharedassets0.assets");
        serialize::ObjectHandle th = assets::db().find(sf, 100);
        serialize::ObjectHandle xh = assets::db().find(sf, 200);

        auto* t1 = dynamic_cast<render::Texture2D*>(assets::load(th));
        auto* x1 = dynamic_cast<TextAsset*>(assets::load(xh));
        expect(t1 != nullptr && x1 != nullptr && t1->persistent_asset && x1->persistent_asset,
               "initial assets::load creates persistent Texture2D and TextAsset");
        if (t1 && x1) {
            auto* g1 = static_cast<MockTexture*>(t1->gpu());
            expect(g1 != nullptr && g1->mip0 == rgba && dev.live_textures == 1,
                   "initial Texture2D::gpu() uploads expected RGBA bytes");
            expect(x1->bytes == text_body, "initial TextAsset holds expected bytes");
            const int32_t t1_id = t1->instance_id;
            const int32_t x1_id = x1->instance_id;

            player::unload_unused_assets("test-reload");
            expect(!assets::is_loaded(th) && !assets::is_loaded(xh),
                   "UnloadUnusedAssets evicts unloaded assets from assets::g_cache");
            expect(!find_object(t1_id) && !find_object(x1_id) && dev.live_textures == 0,
                   "old Texture2D and TextAsset and GPU texture are freed");

            auto* t2 = dynamic_cast<render::Texture2D*>(assets::load(th));
            auto* x2 = dynamic_cast<TextAsset*>(assets::load(xh));
            expect(t2 != nullptr && x2 != nullptr && t2->instance_id == t1_id && x2->instance_id == x1_id,
                   "assets::load reloads Texture2D and TextAsset with their original persistent instance_ids");
            if (t2 && x2) {
                auto* g2 = static_cast<MockTexture*>(t2->gpu());
                expect(g2 != nullptr && g2->mip0 == rgba && dev.live_textures == 1,
                       "reloaded Texture2D uploads byte-identical RGBA data");
                expect(x2->bytes == text_body, "reloaded TextAsset reads identical text bytes");
            }
        }

        // Resources.UnloadAsset on a readable texture, then a partial CPU write (SetPixel): the untouched pixels are
        // the asset's, read back in, not zeros.
        {
            auto* rt = dynamic_cast<render::Texture2D*>(assets::load(assets::db().find(sf, 101)));
            expect(rt != nullptr && rt->readable, "the readable texture loads");
            if (rt) {
                std::vector<uint8_t> before;
                expect(rt->read_rgba8(0, 0, 4, 4, before) && before == rgba, "its pixels are the asset's");
                expect(rt->unload_asset_data() && rt->pixels.empty(), "UnloadAsset drops its pixels");
                rt->cpu_rgba8();
                std::memcpy(rt->pixels.data(), "\x01\x02\x03\x04", 4);  // SetPixel(0, 0)
                std::vector<uint8_t> want = rgba;
                std::memcpy(want.data(), "\x01\x02\x03\x04", 4);
                expect(rt->pixels == want, "a write after UnloadAsset keeps the asset's other pixels");
                expect(!rt->unload_asset_data(), "and the written texture is a script's now: UnloadAsset keeps it");
            }
        }

        // Two baked slots with a hole, a renderer using slot 1 and three distinct scene-local texture PPtrs.
        std::vector<uint8_t> renderer, maps;
        push_le16(renderer, 1);
        push_le16(renderer, 0xffff);
        for (uint32_t bits : {0x3f000000u, 0x3e800000u, 0xbe000000u, 0x3f400000u}) push_le32(renderer, bits);
        push_le32(maps, 2);
        for (int path : {0, 0, 0, 3, 4, 5}) {
            push_le32(maps, 0);
            push_le64(maps, path);
        }
        push_le32(maps, 1);
        write_bytes(data_dir / "level0", build_serialized_file({
            {1, 23, renderer}, {2, 157, maps},
            {3, 28, make_texture2d_payload("Color", 4, 4, rgba)},
            {4, 28, make_texture2d_payload("Direction", 4, 4, rgba)},
            {5, 28, make_texture2d_payload("Mask", 4, 4, rgba)},
        }));
        auto* level = assets::db().file("level0");
        assets::SceneLoadScope scope(level);
        auto load = [&](int path) { return assets::load(assets::db().find(level, path)); };
        auto* surface = dynamic_cast<render::MeshRenderer*>(load(1));
        auto* settings = dynamic_cast<render::LightmapSettings*>(load(2));
        auto* color = load(3);
        auto* direction = load(4);
        auto* mask = load(5);
        const int32_t scene = player::add_empty_scene_for_test("Lightmaps", {surface, settings, color, direction, mask});
        auto baked = render::baked_lightmap(surface);
        expect(surface && surface->lightmap(true).index == -1 && baked.scale_offset.x == 0.5f &&
                   baked.scale_offset.y == 0.25f && baked.scale_offset.z == -0.125f && baked.scale_offset.w == 0.75f,
               "MeshRenderer deserializes the atlas transform and unassigned realtime index");
        expect(settings && render::lightmaps().size() == 2 && !render::lightmaps()[0].color() && baked.mode == 1 &&
                   color && direction && mask && baked.color == color && baked.direction == direction &&
                   baked.shadow_mask == mask,
               "scene resolves all three baked texture PPtrs without compacting empty slots");
        player::unload_scene_runtime(scene);
        expect(render::lightmaps().empty(), "unload clears the scene lightmap array");

        // Re-entrant assets::managed_class_of() while g_cache holds kLoadingSentinel() (0x1) must not dereference 0x1.
        {
            static bool factory_ran = false;
            static Il2CppClass* reentrant_cls = reinterpret_cast<Il2CppClass*>(uintptr_t(0xDEAD));
            factory_ran = false;
            reentrant_cls = reinterpret_cast<Il2CppClass*>(uintptr_t(0xDEAD));
            struct FactoryGuard {
                ClassID id;
                assets::Factory prev;
                ~FactoryGuard() { assets::register_factory(id, prev); }
            } restore_mb_factory{
                ClassID::MonoBehaviour,
                assets::register_factory(ClassID::MonoBehaviour, [](serialize::ObjectHandle h) -> Object* {
                    factory_ran = true;
                    // Called before adopt(), while g_cache[h] == kLoadingSentinel() (0x1).
                    reentrant_cls = assets::managed_class_of(h);
                    auto* mb = new MonoBehaviour();
                    return mb;
                })};
            Object* loaded_mb = assets::load(assets::db().find(sf, 302));
            expect(factory_ran && loaded_mb != nullptr && reentrant_cls == nullptr,
                   "assets::managed_class_of() skips kLoadingSentinel() without crashing during re-entrant load");
            if (loaded_mb) {
                assets::forget_object(loaded_mb);
                retire_object(loaded_mb);
                flush_graveyard();
            }
        }

        // Clean up reloaded assets so subsequent tests start clean.
        player::unload_unused_assets("test-reload-cleanup");
    }

    // 5. LoadSceneMode.Single automatically unloads unused assets; Additive does not.
    {
        const int32_t s_a = player::add_empty_scene_for_test("SceneA");
        (void)s_a;
        auto* tex = new render::Texture2D();
        tex->persistent_asset = true;
        const int32_t tex_id = tex->instance_id;

        player::load_empty_scene_for_test("SceneAdditive", /*Additive=*/1, nullptr);
        expect(find_object(tex_id) != nullptr, "LoadSceneMode.Additive does not run UnloadUnusedAssets");

        const int32_t single = player::load_empty_scene_for_test("SceneSingle", /*Single=*/0, nullptr);
        expect(find_object(tex_id) == nullptr, "LoadSceneMode.Single automatically runs UnloadUnusedAssets");
        player::unload_scene_runtime(single);
    }

    // 5b. Trivial-scene LoadScene(Single) UnloadUnusedAssets deferral safety:
    //     - defaults to OFF (opt-in via RADICAL_SKIP_TRIVIAL_SCENE_UNLOAD=1), so default mode
    //       ALWAYS reclaims large persistent assets dropped by a tiny scene even under healthy C-heap;
    //     - when opted in (`=1`), skips tiny scenes without heavy assets under healthy C-heap,
    //       still runs on heavy outgoing assets (>=4 MiB Texture2D / RenderTexture / AudioClip),
    //       low C-heap, non-trivial scenes (>=128 GOs), after 6 consecutive skips, or when
    //       cumulative standalone unloads or creations reach 256.
    {
        static int64_t g_fake_free_heap = int64_t(64) << 20;
        player::set_trivial_unload_c_heap_probe_for_test([]() -> int64_t { return g_fake_free_heap; });

        // Populate 1,100 DontDestroyOnLoad GameObjects to cross the 1024 live-object threshold.
        std::vector<GameObject*> ddol_pad;
        ddol_pad.reserve(1100);
        for (int i = 0; i < 1100; ++i) {
            auto* g = new GameObject();
            g->scene_handle = -1;
            ddol_pad.push_back(g);
        }

        // Default mode (env unset): tiny scene dropping a large (1024x1024) persistent asset MUST reclaim it.
        radical::test::set_env("RADICAL_SKIP_TRIVIAL_SCENE_UNLOAD", "");
        auto* large_dropped = new render::Texture2D();
        large_dropped->persistent_asset = true;
        large_dropped->width = 1024;
        large_dropped->height = 1024;
        const int32_t large_dropped_id = large_dropped->instance_id;
        (void)player::load_scene_for_test("TinyDefault1", 0,
            [&](std::vector<GameObject*>& gos, std::vector<Object*>&) {
                auto* g = new GameObject();
                g->add_component(new Transform(), false);
                auto* cr = new render::CanvasRenderer();
                cr->ensure_data().texture = large_dropped;
                g->add_component(cr, false);
                gos.push_back(g);
            });
        player::unload_unused_assets("test-default-mode-baseline");
        expect(find_object(large_dropped_id) != nullptr,
               "default mode baseline: large persistent asset kept alive while referenced by tiny scene");
        const uint64_t def_runs0 = player::unload_unused_run_count_for_test();
        const uint64_t def_skips0 = player::unload_unused_skip_count_for_test();
        const int32_t s_def2 = player::load_empty_scene_for_test("TinyDefault2", 0, nullptr);
        expect(player::unload_unused_run_count_for_test() == def_runs0 + 1 &&
                   player::unload_unused_skip_count_for_test() == def_skips0 &&
                   find_object(large_dropped_id) == nullptr,
               "default mode (opt-in off): tiny scene unloading large persistent asset runs UnloadUnusedAssets and reclaims it");
        (void)s_def2;

        // Opt-in mode: enable RADICAL_SKIP_TRIVIAL_SCENE_UNLOAD=1.
        radical::test::set_env("RADICAL_SKIP_TRIVIAL_SCENE_UNLOAD", "1");
        (void)player::load_scene_for_test("TinySplash1", 0,
            [](std::vector<GameObject*>& gos, std::vector<Object*>&) {
                for (int i = 0; i < 10; ++i) {
                    auto* g = new GameObject();
                    g->add_component(new Transform(), false);
                    gos.push_back(g);
                }
            });
        player::unload_unused_assets("test-trivial-baseline");

        const uint64_t runs0 = player::unload_unused_run_count_for_test();
        const uint64_t skips0 = player::unload_unused_skip_count_for_test();
        (void)player::load_scene_for_test("TinySplash2", 0,
            [](std::vector<GameObject*>& gos, std::vector<Object*>&) {
                for (int i = 0; i < 10; ++i) {
                    auto* g = new GameObject();
                    g->add_component(new Transform(), false);
                    gos.push_back(g);
                }
            });
        expect(player::unload_unused_skip_count_for_test() == skips0 + 1 &&
                   player::unload_unused_run_count_for_test() == runs0,
               "opt-in trivial LoadScene(Single) skips redundant UnloadUnusedAssets under healthy memory");

        // Heavy-asset safety under opt-in: tiny scene referencing a >=4 MiB Texture2D, Camera.target_texture,
        // SpriteMask.sprite, CanvasRenderer.pop_materials, or Renderer per-material PropertyBlock forces UnloadUnusedAssets.
        auto* heavy_tex = new render::Texture2D();
        heavy_tex->persistent_asset = true;
        heavy_tex->width = 1024;
        heavy_tex->height = 1024;  // 4 MiB RGBA
        const int32_t heavy_tex_id = heavy_tex->instance_id;
        (void)player::load_scene_for_test("TinyWithHeavyTex", 0,
            [&](std::vector<GameObject*>& gos, std::vector<Object*>&) {
                auto* g = new GameObject();
                g->add_component(new Transform(), false);
                auto* cr = new render::CanvasRenderer();
                cr->ensure_data().texture = heavy_tex;
                g->add_component(cr, false);
                gos.push_back(g);
            });
        player::unload_unused_assets("test-heavy-baseline");
        const uint64_t runs_before_heavy = player::unload_unused_run_count_for_test();
        (void)player::load_empty_scene_for_test("AfterHeavyTiny", 0, nullptr);
        expect(player::unload_unused_run_count_for_test() == runs_before_heavy + 1 &&
                   find_object(heavy_tex_id) == nullptr,
               "opt-in: tiny scene owning >=4 MiB Texture2D forces UnloadUnusedAssets and reclaims it");

        // Camera.target_texture (RenderTexture)
        auto* heavy_rt = new render::RenderTexture();
        heavy_rt->persistent_asset = true;
        const int32_t heavy_rt_id = heavy_rt->instance_id;
        (void)player::load_scene_for_test("TinyWithCamRT", 0,
            [&](std::vector<GameObject*>& gos, std::vector<Object*>&) {
                auto* g = new GameObject();
                g->add_component(new Transform(), false);
                auto* cam = new Camera();
                cam->target_texture = heavy_rt;
                g->add_component(cam, false);
                gos.push_back(g);
            });
        player::unload_unused_assets("test-heavy-cam-baseline");
        const uint64_t runs_before_cam = player::unload_unused_run_count_for_test();
        (void)player::load_empty_scene_for_test("AfterHeavyCam", 0, nullptr);
        expect(player::unload_unused_run_count_for_test() == runs_before_cam + 1 &&
                   find_object(heavy_rt_id) == nullptr,
               "opt-in: tiny scene with Camera.target_texture forces UnloadUnusedAssets and reclaims it");

        // SpriteMask.sprite (>= 4 MiB Texture2D)
        auto* heavy_mask_tex = new render::Texture2D();
        heavy_mask_tex->persistent_asset = true;
        heavy_mask_tex->width = 1024;
        heavy_mask_tex->height = 1024;
        auto* heavy_mask_sp = new render::Sprite();
        heavy_mask_sp->persistent_asset = true;
        heavy_mask_sp->texture = heavy_mask_tex;
        const int32_t heavy_mask_tex_id = heavy_mask_tex->instance_id;
        (void)player::load_scene_for_test("TinyWithMask", 0,
            [&](std::vector<GameObject*>& gos, std::vector<Object*>&) {
                auto* g = new GameObject();
                g->add_component(new Transform(), false);
                auto* sm = new render::SpriteMask();
                sm->sprite = heavy_mask_sp;
                g->add_component(sm, false);
                gos.push_back(g);
            });
        player::unload_unused_assets("test-heavy-mask-baseline");
        const uint64_t runs_before_mask = player::unload_unused_run_count_for_test();
        (void)player::load_empty_scene_for_test("AfterHeavyMask", 0, nullptr);
        expect(player::unload_unused_run_count_for_test() == runs_before_mask + 1 &&
                   find_object(heavy_mask_tex_id) == nullptr,
               "opt-in: tiny scene with heavy SpriteMask.sprite forces UnloadUnusedAssets and reclaims it");

        // CanvasRenderer.pop_materials (>= 4 MiB Texture2D)
        auto* heavy_pop_tex = new render::Texture2D();
        heavy_pop_tex->persistent_asset = true;
        heavy_pop_tex->width = 1024;
        heavy_pop_tex->height = 1024;
        auto* heavy_pop_mat = new render::Material();
        heavy_pop_mat->persistent_asset = true;
        heavy_pop_mat->props.set_texture(render::property_id("_MainTex"), heavy_pop_tex);
        const int32_t heavy_pop_tex_id = heavy_pop_tex->instance_id;
        (void)player::load_scene_for_test("TinyWithPopMat", 0,
            [&](std::vector<GameObject*>& gos, std::vector<Object*>&) {
                auto* g = new GameObject();
                g->add_component(new Transform(), false);
                auto* cr = new render::CanvasRenderer();
                cr->ensure_data().pop_materials.push_back(heavy_pop_mat);
                g->add_component(cr, false);
                gos.push_back(g);
            });
        player::unload_unused_assets("test-heavy-pop-baseline");
        const uint64_t runs_before_pop = player::unload_unused_run_count_for_test();
        (void)player::load_empty_scene_for_test("AfterHeavyPop", 0, nullptr);
        expect(player::unload_unused_run_count_for_test() == runs_before_pop + 1 &&
                   find_object(heavy_pop_tex_id) == nullptr,
               "opt-in: tiny scene with heavy CanvasRenderer.pop_materials forces UnloadUnusedAssets and reclaims it");

        // Renderer per-material PropertyBlock texture (>= 4 MiB Texture2D)
        auto* heavy_mpb_tex = new render::Texture2D();
        heavy_mpb_tex->persistent_asset = true;
        heavy_mpb_tex->width = 1024;
        heavy_mpb_tex->height = 1024;
        const int32_t heavy_mpb_tex_id = heavy_mpb_tex->instance_id;
        (void)player::load_scene_for_test("TinyWithMatPB", 0,
            [&](std::vector<GameObject*>& gos, std::vector<Object*>&) {
                auto* g = new GameObject();
                g->add_component(new Transform(), false);
                auto* sr = new render::SpriteRenderer();
                sr->edit_property_block_for_material(0).set_texture(render::property_id("_MainTex"), heavy_mpb_tex);
                g->add_component(sr, false);
                gos.push_back(g);
            });
        player::unload_unused_assets("test-heavy-mpb-baseline");
        const uint64_t runs_before_mpb = player::unload_unused_run_count_for_test();
        (void)player::load_empty_scene_for_test("AfterHeavyMatPB", 0, nullptr);
        expect(player::unload_unused_run_count_for_test() == runs_before_mpb + 1 &&
                   find_object(heavy_mpb_tex_id) == nullptr,
               "opt-in: tiny scene with heavy Renderer per-material PropertyBlock texture forces UnloadUnusedAssets and reclaims it");

        // Scene-owned baked lightmap backed by a large shared persistent Texture2D (>= 4 MiB)
        auto* heavy_lm_tex = new render::Texture2D();
        heavy_lm_tex->persistent_asset = true;
        heavy_lm_tex->width = 1024;
        heavy_lm_tex->height = 1024;
        const int32_t heavy_lm_tex_id = heavy_lm_tex->instance_id;
        const int32_t lm_scene = player::load_scene_for_test("TinyWithBakedLightmap", 0,
            [](std::vector<GameObject*>& gos, std::vector<Object*>&) {
                auto* g = new GameObject();
                g->add_component(new Transform(), false);
                gos.push_back(g);
            });
        auto* lm_settings = new render::LightmapSettings();
        lm_settings->maps.push_back({heavy_lm_tex_id, 0, 0, 0});
        render::add_scene_lightmaps(lm_scene, *lm_settings, {});
        retire_object(lm_settings);
        flush_graveyard();
        player::unload_unused_assets("test-heavy-lightmap-baseline");
        expect(find_object(heavy_lm_tex_id) != nullptr,
               "opt-in baseline: shared baked lightmap texture stays alive while owned by scene");
        const uint64_t runs_before_lm = player::unload_unused_run_count_for_test();
        (void)player::load_empty_scene_for_test("AfterHeavyLightmap", 0, nullptr);
        expect(player::unload_unused_run_count_for_test() == runs_before_lm + 1 &&
                   find_object(heavy_lm_tex_id) == nullptr,
               "opt-in: tiny scene owning large shared baked lightmap forces UnloadUnusedAssets and reclaims it");

        // Low C-heap headroom forces UnloadUnusedAssets to run even on a tiny scene.
        auto* unref_low_mem = new render::Texture2D();
        unref_low_mem->persistent_asset = true;
        const int32_t unref_low_id = unref_low_mem->instance_id;
        g_fake_free_heap = int64_t(12) << 20;  // below 24 MiB threshold
        const uint64_t runs_before_low = player::unload_unused_run_count_for_test();
        (void)player::load_scene_for_test("TinyLowMem", 0,
            [](std::vector<GameObject*>& gos, std::vector<Object*>&) {
                auto* g = new GameObject();
                g->add_component(new Transform(), false);
                gos.push_back(g);
            });
        expect(player::unload_unused_run_count_for_test() == runs_before_low + 1 && find_object(unref_low_id) == nullptr,
               "opt-in: low C-heap headroom forces UnloadUnusedAssets even for trivial scenes");
        g_fake_free_heap = int64_t(64) << 20;

        // Non-trivial scene (>= 128 GOs) forces UnloadUnusedAssets to run when unloaded.
        (void)player::load_scene_for_test("BigFloor", 0,
            [](std::vector<GameObject*>& gos, std::vector<Object*>&) {
                for (int i = 0; i < 140; ++i) {
                    auto* g = new GameObject();
                    g->add_component(new Transform(), false);
                    gos.push_back(g);
                }
            });
        player::unload_unused_assets("test-trivial-big-baseline");
        auto* unref_big = new render::Texture2D();
        unref_big->persistent_asset = true;
        const int32_t unref_big_id = unref_big->instance_id;
        const uint64_t runs_before_big = player::unload_unused_run_count_for_test();
        (void)player::load_empty_scene_for_test("AfterBig", 0, nullptr);
        expect(player::unload_unused_run_count_for_test() == runs_before_big + 1 &&
                   find_object(unref_big_id) == nullptr,
               "opt-in: unloading a non-trivial scene (>=128 GOs) always runs UnloadUnusedAssets");

        // 6-skip boundary: 6 consecutive trivial skips succeed; the 7th forces UnloadUnusedAssets.
        player::unload_unused_assets("test-6-skip-baseline");
        const uint64_t runs_6 = player::unload_unused_run_count_for_test();
        const uint64_t skips_6 = player::unload_unused_skip_count_for_test();
        for (int i = 0; i < 6; ++i) {
            (void)player::load_empty_scene_for_test("TinySkip_" + std::to_string(i), 0, nullptr);
        }
        expect(player::unload_unused_skip_count_for_test() == skips_6 + 6 &&
                   player::unload_unused_run_count_for_test() == runs_6,
               "opt-in: 6 consecutive trivial single-scene loads skip cleanly");
        (void)player::load_empty_scene_for_test("TinySkip7ForcesRun", 0, nullptr);
        expect(player::unload_unused_skip_count_for_test() == skips_6 + 6 &&
                   player::unload_unused_run_count_for_test() == runs_6 + 1,
               "opt-in: 7th consecutive trivial single-scene load forces UnloadUnusedAssets");

        // Cumulative standalone limit (>= 256): 3 tiny scenes unloading 100 standalone objects each force run on 3rd.
        auto load_tiny_standalone = [](const char* name) {
            return player::load_scene_for_test(name, 0,
                [](std::vector<GameObject*>&, std::vector<Object*>& standalone) {
                    for (int i = 0; i < 100; ++i) {
                        auto* t = new render::Texture2D();
                        t->from_scene_file = true;
                        standalone.push_back(t);
                    }
                });
        };
        (void)load_tiny_standalone("StandaloneSeed");
        player::unload_unused_assets("test-standalone-limit-baseline");
        const uint64_t runs_sa = player::unload_unused_run_count_for_test();
        (void)load_tiny_standalone("Standalone1");  // unloads 100 -> skip
        (void)load_tiny_standalone("Standalone2");  // unloads 200 -> skip
        expect(player::unload_unused_run_count_for_test() == runs_sa,
               "opt-in: cumulative standalone < 256 skips UnloadUnusedAssets");
        (void)player::load_empty_scene_for_test("Standalone3ForcesRun", 0, nullptr);  // unloads 300 >= 256 -> run
        expect(player::unload_unused_run_count_for_test() == runs_sa + 1,
               "opt-in: cumulative standalone >= 256 forces UnloadUnusedAssets");

        // Cumulative creation limit (>= 256): creating 260 persistent assets triggers UnloadUnusedAssets.
        player::unload_unused_assets("test-creation-limit-baseline");
        const uint64_t runs_cr = player::unload_unused_run_count_for_test();
        std::vector<int32_t> created_ids;
        created_ids.reserve(260);
        for (int i = 0; i < 260; ++i) {
            auto* t = new render::Texture2D();
            t->persistent_asset = true;
            created_ids.push_back(t->instance_id);
        }
        const int32_t s_after_create = player::load_empty_scene_for_test("AfterCreations", 0, nullptr);
        expect(player::unload_unused_run_count_for_test() == runs_cr + 1 &&
                   find_object(created_ids.front()) == nullptr,
               "opt-in: cumulative object creation >= 256 forces UnloadUnusedAssets and reclaims unreferenced assets");

        // Restore default env (off).
        radical::test::set_env("RADICAL_SKIP_TRIVIAL_SCENE_UNLOAD", "");
        player::unload_scene_runtime(s_after_create);
        for (GameObject* g : ddol_pad) retire_object(g);
        flush_graveyard();
        player::set_trivial_unload_c_heap_probe_for_test(nullptr);
    }

    // 6. Managed GC weak-handle probe: frees dead wrapped assets, keeps GC-surviving wrappers and their native
    //    targets (even when the target's own wrapper was collected), and preserves wrapped assets when GC is disabled.
    {
        il2cpp::il2cpp_gc_alloc_fixed = mock_alloc_fixed;
        il2cpp::il2cpp_gc_wbarrier_set_field = mock_wbarrier;
        il2cpp::il2cpp_object_get_class = mock_obj_class;
        il2cpp::il2cpp_gchandle_new = mock_gchandle_new;
        il2cpp::il2cpp_gchandle_new_weakref = mock_gchandle_new_weakref;
        il2cpp::il2cpp_gchandle_get_target = mock_gchandle_get_target;
        il2cpp::il2cpp_gchandle_free = mock_gchandle_free;
        il2cpp::il2cpp_gc_collect = mock_gc_collect;
        il2cpp::il2cpp_gc_is_disabled = mock_gc_is_disabled;
        il2cpp::il2cpp_gc_is_incremental = mock_gc_is_incremental;
        g_mock_gc.reset();

        MockManagedObj w_kept_sprite{};
        MockManagedObj w_native_tex{};
        MockManagedObj w_dead_tex{};
        auto* kept_sprite_obj = reinterpret_cast<Il2CppObject*>(&w_kept_sprite);
        auto* native_tex_obj = reinterpret_cast<Il2CppObject*>(&w_native_tex);
        auto* dead_tex_obj = reinterpret_cast<Il2CppObject*>(&w_dead_tex);

        auto* native_tex = new render::Texture2D();
        native_tex->persistent_asset = true;
        native_tex->reinitialize(4, 4, false, 0xffaabbccu);
        native_tex->gpu();
        managed::bind_wrapper(native_tex, native_tex_obj);

        auto* kept_sprite = new render::Sprite();
        kept_sprite->persistent_asset = true;
        kept_sprite->texture = native_tex;
        managed::bind_wrapper(kept_sprite, kept_sprite_obj);
        // Simulate a C# static field holding ONLY the Sprite wrapper (not its Texture2D wrapper).
        g_mock_gc.managed_roots.insert(kept_sprite_obj);

        auto* dead_tex = new render::Texture2D();
        dead_tex->persistent_asset = true;
        dead_tex->reinitialize(4, 4, false, 0xffddeeffu);
        dead_tex->gpu();
        managed::bind_wrapper(dead_tex, dead_tex_obj);
        expect(managed::return_object(dead_tex) != 0, "dead_tex has a strong return_object GC handle before probe");
        const int32_t dead_id = dead_tex->instance_id;

        const player::UnloadUnusedAssetsStats st = player::unload_unused_assets("test-gc-probe");
        expect(st.gc_probed && g_mock_gc.collect_calls >= 1, "UnloadUnusedAssets ran the GC weak-handle probe");
        expect(find_object(dead_id) == nullptr, "unrooted wrapped Texture2D is unloaded even after return_object()");
        expect(!kept_sprite->is_destroyed() && managed::bound_wrapper(kept_sprite) == kept_sprite_obj,
               "GC-rooted Sprite survives with its original wrapper re-bound");
        expect(!native_tex->is_destroyed() && !managed::has_wrapper(native_tex),
               "Texture2D natively referenced by surviving Sprite stays alive even after its own wrapper was collected");
        expect(dev.live_textures == 1, "only the surviving Texture2D keeps its GPU texture");

        // When GC is disabled, wrapped assets are conservatively kept.
        g_mock_gc.gc_disabled = true;
        MockManagedObj w_disabled_tex{};
        auto* disabled_tex = new render::Texture2D();
        disabled_tex->persistent_asset = true;
        managed::bind_wrapper(disabled_tex, reinterpret_cast<Il2CppObject*>(&w_disabled_tex));
        const player::UnloadUnusedAssetsStats st_dis = player::unload_unused_assets("test-gc-disabled");
        expect(!st_dis.gc_probed && !disabled_tex->is_destroyed(),
               "wrapped asset is conservatively kept when GC is disabled");

        g_mock_gc.managed_roots.clear();
        g_mock_gc.gc_disabled = false;
        player::unload_unused_assets("test-gc-cleanup");
        expect(dev.live_textures == 0, "clearing managed roots lets remaining Sprite and Texture2D unload");

        // 7. Rescuing a wrapped serialized prefab conservatively keeps its component wrappers alive without resetting
        //    state, while unwrapped prefabs and single-wrapped non-MonoBehaviour prefabs still unload.
        {
            serialize::SerializedFile* sf = assets::db().file("sharedassets0.assets");
            auto* prefab_go = new GameObject();
            prefab_go->name = "PooledPrefab";
            assets::adopt(assets::db().find(sf, 300), prefab_go);
            auto* prefab_tr = new Transform();
            prefab_tr->persistent_asset = true;
            prefab_go->add_component(prefab_tr);
            auto* prefab_mb = new MonoBehaviour();
            assets::adopt(assets::db().find(sf, 301), prefab_mb);
            prefab_go->add_component(prefab_mb);
            expect(bool(assets::handle_of(prefab_mb)),
                   "prefab MonoBehaviour has a serialized handle (not an unconditional runtime-added root)");

            MockManagedObj w_prefab_go{};
            MockManagedObj w_prefab_mb{};
            w_prefab_mb.sentinel = 4242;
            auto* go_obj = reinterpret_cast<Il2CppObject*>(&w_prefab_go);
            auto* mb_obj = reinterpret_cast<Il2CppObject*>(&w_prefab_mb);
            managed::bind_wrapper(prefab_go, go_obj);
            managed::bind_wrapper(prefab_mb, mb_obj);
            // Hold ONLY the prefab GameObject wrapper in C# (not the component wrapper directly).
            g_mock_gc.managed_roots.insert(go_obj);

            // A single-wrapped visual-only prefab (no MonoBehaviour) with no C# root must still unload.
            auto* dead_prefab = new GameObject();
            dead_prefab->persistent_asset = true;
            auto* dead_sr = new render::SpriteRenderer();
            dead_sr->persistent_asset = true;
            dead_prefab->add_component(dead_sr);
            MockManagedObj w_dead_prefab{};
            managed::bind_wrapper(dead_prefab, reinterpret_cast<Il2CppObject*>(&w_dead_prefab));
            const int32_t dead_prefab_id = dead_prefab->instance_id;

            player::unload_unused_assets("test-prefab-preserve-state");
            expect(!prefab_go->is_destroyed() && !prefab_mb->is_destroyed(),
                   "wrapped prefab GameObject and its MonoBehaviour survive UnloadUnusedAssets");
            expect(managed::bound_wrapper(prefab_mb) == mb_obj && w_prefab_mb.sentinel == 4242,
                   "prefab MonoBehaviour keeps its exact original managed wrapper and runtime state without reset");
            expect(find_object(dead_prefab_id) == nullptr,
                   "unrooted visual-only wrapped prefab without MonoBehaviour still unloads");

            g_mock_gc.managed_roots.clear();
            assets::forget_object(prefab_mb);
            assets::forget_object(prefab_go);
            retire_object(prefab_mb);
            retire_object(prefab_tr);
            retire_object(prefab_go);
            flush_graveyard();
        }

        il2cpp::il2cpp_gc_alloc_fixed = nullptr;
        il2cpp::il2cpp_gc_wbarrier_set_field = nullptr;
        il2cpp::il2cpp_object_get_class = nullptr;
        il2cpp::il2cpp_gchandle_new = nullptr;
        il2cpp::il2cpp_gchandle_new_weakref = nullptr;
        il2cpp::il2cpp_gchandle_get_target = nullptr;
        il2cpp::il2cpp_gchandle_free = nullptr;
        il2cpp::il2cpp_gc_collect = nullptr;
        il2cpp::il2cpp_gc_is_disabled = nullptr;
        il2cpp::il2cpp_gc_is_incremental = nullptr;
    }

    // 8. Animator saved asset references (def_obj in runtime and active Timeline slots) survive UnloadUnusedAssets
    //    even after an animation swaps the renderer's sprite away from A to B and A appears nowhere else.
    {
        const int32_t s_anim = player::add_empty_scene_for_test("SceneAnimSavedRefs");
        auto* root = new GameObject();
        root->name = "AnimRoot";
        root->scene_handle = s_anim;
        root->add_component(new Transform());
        auto* sr = new render::SpriteRenderer();
        root->add_component(sr);
        auto* animator = new Animator();
        root->add_component(animator);

        auto* tex_a = new render::Texture2D();
        tex_a->persistent_asset = true;
        tex_a->reinitialize(4, 4, false, 0xff112233u);
        auto* sprite_a = new render::Sprite();
        sprite_a->persistent_asset = true;
        sprite_a->texture = tex_a;
        sr->sprite = sprite_a;

        auto* tex_b = new render::Texture2D();
        tex_b->persistent_asset = true;
        tex_b->reinitialize(4, 4, false, 0xff445566u);
        auto* sprite_b = new render::Sprite();
        sprite_b->persistent_asset = true;
        sprite_b->texture = tex_b;

        // Clip that constantly sets SpriteRenderer.sprite = sprite_b (sprite_a appears nowhere in the clip).
        auto clip_data = std::make_shared<anim::ClipData>();
        {
            anim::Binding b;
            b.path = 0;  // root itself
            b.attribute = 0;
            b.type_id = 212;
            b.custom_type = anim::kCustomSpriteRenderer;
            b.is_pptr = true;
            b.first_curve = 0;
            clip_data->bindings.push_back(b);
            clip_data->start = 0.0f;
            clip_data->stop = 1.0f;
            clip_data->loop_time = true;
            clip_data->constants = {0.0f};
            clip_data->pptrs.resize(1);
            clip_data->pptr_ids = {sprite_b->instance_id};
            clip_data->pptr_resolved = {1};
        }
        auto* clip = new AnimationClip();
        clip->persistent_asset = true;
        clip->name = "SwapToB";
        clip->length = 1.0f;
        clip->loop_time = true;
        clip->data = clip_data;

        auto ctrl_data = std::make_shared<anim::ControllerData>();
        {
            anim::StateMachine sm;
            sm.default_state = 0;
            anim::State st;
            st.name_hash = 100;
            st.path_hash = 100;
            st.full_path_hash = 100;
            st.write_defaults = true;
            st.speed = 1.0f;
            st.blend_tree_index = {0};
            anim::BlendTree bt;
            anim::BlendNode leaf;
            leaf.clip_index = 0;
            bt.nodes.push_back(leaf);
            st.blend_trees.push_back(bt);
            sm.states.push_back(st);
            ctrl_data->state_machines.push_back(sm);
            anim::Layer l;
            l.default_weight = 1.0f;
            ctrl_data->layers.push_back(l);
        }
        auto* ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
        ctrl->persistent_asset = true;
        ctrl->data = ctrl_data;
        ctrl->clips = {clip};
        animator->controller = ctrl;
        animator->ensure_initialized();

        // Step Animator: binds def_obj = sprite_a and writes sprite_b to sr->sprite.
        anim::update_one(animator, 0.1f);
        expect(sr->sprite == sprite_b, "Animator swapped SpriteRenderer.sprite from A to B");

        // Also exercise an active Timeline slot holding a saved sprite on a second Animator.
        auto* tl_root = new GameObject();
        tl_root->name = "TlRoot";
        tl_root->scene_handle = s_anim;
        tl_root->add_component(new Transform());
        auto* tl_sr = new render::SpriteRenderer();
        tl_root->add_component(tl_sr);
        auto* tl_anim = new Animator();
        tl_anim->controller = ctrl;
        tl_root->add_component(tl_anim);
        auto* tex_tl_a = new render::Texture2D();
        tex_tl_a->persistent_asset = true;
        auto* sprite_tl_a = new render::Sprite();
        sprite_tl_a->persistent_asset = true;
        sprite_tl_a->texture = tex_tl_a;
        tl_sr->sprite = sprite_tl_a;

        const int32_t fake_director_id = 123456;
        anim::TimelineSample smp;
        smp.clip_id = clip->instance_id;
        smp.time = 0.0f;
        smp.weight = 1.0f;
        anim::set_timeline_pose(tl_anim, fake_director_id, {{smp}});
        anim::apply_timeline_now(tl_anim);
        expect(tl_sr->sprite == sprite_b, "Timeline swapped tl_sr->sprite from tl_a to B");

        const int32_t sprite_a_id = sprite_a->instance_id;
        const int32_t tex_a_id = tex_a->instance_id;
        const int32_t sprite_tl_a_id = sprite_tl_a->instance_id;
        const int32_t tex_tl_a_id = tex_tl_a->instance_id;

        player::unload_unused_assets("test-animator-saved-refs");
        expect(find_object(sprite_a_id) == sprite_a && find_object(tex_a_id) == tex_a,
               "Animator runtime Slot::def_obj keeps sprite A and its Texture2D alive");
        expect(find_object(sprite_tl_a_id) == sprite_tl_a && find_object(tex_tl_a_id) == tex_tl_a,
               "Animator timeline Slot::def_obj keeps timeline default sprite and Texture2D alive");
        anim::release_timeline(tl_anim, fake_director_id);
        player::unload_unused_assets("test-released-timeline");
        expect(find_object(sprite_tl_a_id) == nullptr && find_object(tex_tl_a_id) == nullptr,
               "releasing the track drops its saved sprite and texture");

        anim::write_defaults(animator);
        expect(sr->sprite == sprite_a, "write_defaults restores SpriteRenderer.sprite back to surviving sprite A");

        player::unload_scene_runtime(s_anim);
        player::unload_unused_assets("test-animator-saved-refs-cleanup");
        expect(find_object(sprite_a_id) == nullptr && find_object(sprite_tl_a_id) == nullptr,
               "after Animator scene unloads, previously saved sprites unload cleanly");
    }

    // 9. A same-scene Single reload runs UnloadUnusedAssets after the incoming scene is registered,
    //    so shared assets and mutable ScriptableObjects keep their exact object identity and runtime state.
    {
        auto* shared_tex = new render::Texture2D();
        shared_tex->persistent_asset = true;
        shared_tex->name = "SharedTex";
        auto* shared_so = new MonoBehaviour();  // ScriptableObject (game_object == nullptr)
        shared_so->persistent_asset = true;
        shared_so->name = "RuntimeMutatedState";
        auto* old_only_tex = new render::Texture2D();
        old_only_tex->persistent_asset = true;

        const char* scene_name = "Reload";
        const int32_t s_old = player::add_empty_scene_for_test(scene_name);
        auto* old_go = new GameObject();
        old_go->scene_handle = s_old;
        auto* old_sr = new render::SpriteRenderer();
        auto* old_sp = new render::Sprite();
        old_sp->persistent_asset = true;
        old_sp->texture = old_only_tex;
        old_sr->sprite = old_sp;
        old_go->add_component(old_sr);

        const int32_t shared_tex_id = shared_tex->instance_id;
        const int32_t shared_so_id = shared_so->instance_id;
        const int32_t old_only_id = old_only_tex->instance_id;

        const int32_t s_new = player::load_scene_for_test(
            scene_name, /*Single=*/0,
            [&](std::vector<GameObject*>& gos, std::vector<Object*>& standalones) {
                auto* new_go = new GameObject();
                auto* new_sr = new render::SpriteRenderer();
                auto* new_sp = new render::Sprite();
                new_sp->persistent_asset = true;
                new_sp->texture = shared_tex;
                new_sr->sprite = new_sp;
                new_go->add_component(new_sr);
                gos.push_back(new_go);
                // Incoming scene also references the shared mutable ScriptableObject.
                standalones.push_back(shared_so);
            });
        expect(s_new != 0, "LoadSceneMode.Single reload succeeds");
        expect(find_object(old_only_id) == nullptr, "old-scene-only Texture2D is unloaded on LoadSceneMode.Single");
        expect(find_object(shared_tex_id) == shared_tex && !shared_tex->is_destroyed(),
               "shared Texture2D referenced by incoming scene survives LoadSceneMode.Single without unloading");
        expect(find_object(shared_so_id) == shared_so && !shared_so->is_destroyed() &&
                   shared_so->name == "RuntimeMutatedState",
               "shared mutable ScriptableObject keeps its exact object identity and runtime state across Single load");

        player::unload_scene_runtime(s_new);
        player::unload_unused_assets("test-single-shared-cleanup");
        expect(find_object(shared_tex_id) == nullptr && find_object(shared_so_id) == nullptr,
               "shared assets unload once the reloaded scene is unloaded");
    }

    // 10. Batch-forget cleanup (RenderForgetBatch, AnimationForgetBatch, audio::ClipForgetBatch) + assets::has_handle
    //     + resolve_live_object_ptrs: retiring Textures, RenderTextures, Materials, Meshes, Sprites, AnimationClips,
    //     RuntimeAnimatorControllers, and AudioClips in a batch clears every reference in every surviving holder with
    //     zero dangling pointers.
    {
        auto* tex1 = new render::Texture2D();
        auto* tex2 = new render::Texture2D();
        auto* tex_keep = new render::Texture2D();
        auto* rt1 = new render::RenderTexture();
        auto* mat1 = new render::Material();
        auto* mat_keep = new render::Material();
        auto* mesh1 = new render::Mesh();
        auto* mesh_keep = new render::Mesh();
        auto* sp1 = new render::Sprite();
        auto* sp_keep = new render::Sprite();
        auto* clip1 = new AnimationClip();
        auto* clip_keep = new AnimationClip();
        auto* ctrl1 = new RuntimeAnimatorController(ClassID::AnimatorController);
        auto* ctrl_keep = new RuntimeAnimatorController(ClassID::AnimatorController);
        auto* ov_keep = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
        auto* aclip1 = new AudioClip();
        auto* aclip_keep = new AudioClip();

        // Surviving holders pointing at both dying and kept assets.
        const int32_t prop_main = render::property_id("_MainTex");
        const int32_t prop_aux = render::property_id("_AuxTex");
        mat_keep->props.set_texture(prop_main, tex1);
        mat_keep->props.set_texture(prop_aux, tex_keep);
        render::global_properties().set_texture(prop_main, tex2);
        render::MaterialPropertyBlock* mpb = render::create_property_block_for_test();
        mpb->props.set_texture(prop_main, tex1);
        mpb->props.set_texture(prop_aux, tex_keep);

        auto* cam = new Camera();
        cam->target_texture = rt1;

        sp_keep->texture = tex1;
        sp_keep->alpha_texture = tex2;
        sp_keep->secondary_textures.push_back({"_Sec", tex1});
        sp_keep->secondary_textures.push_back({"_SecKeep", tex_keep});

        auto* sr = new render::SpriteRenderer();
        sr->sprite = sp1;
        sr->set_shared_material(0, mat1);
        sr->set_shared_material(1, mat_keep);
        sr->edit_property_block().set_texture(prop_main, tex2);

        auto* sm = new render::SpriteMask();
        sm->sprite = sp1;
        sm->set_shared_material(0, mat1);

        auto* ss = new render::SpriteShapeRenderer();
        ss->sprites = {sp1, sp_keep};
        ss->fill_texture = tex2;
        ss->set_shared_material(0, mat1);

        auto* mf = new render::MeshFilter();
        mf->shared_mesh = mesh1;
        mf->instanced_mesh = mesh_keep;

        auto* cr = new render::CanvasRenderer();
        {
            auto& d = cr->ensure_data();
            d.texture = tex1;
            d.alpha_texture = tex2;
            d.secondary_textures = {{"_Sec", tex1}, {"_SecKeep", tex_keep}};
            d.materials = {mat1, mat_keep};
            d.pop_materials = {mat1};
            d.source_mesh = mesh1;
        }

        auto* tm = new render::Tilemap();
        tm->sprites = {sp1, sp_keep};

        ctrl_keep->clips = {clip1, clip_keep};
        ov_keep->base_controller = ctrl1;
        ov_keep->overrides = {{clip1, clip_keep}, {clip_keep, clip_keep}};

        auto* anim = new Animator();
        anim->controller = ctrl1;

        auto* asrc = new audio::AudioSourceComponent();
        asrc->clip = aclip1;

        // Exercise assets::has_handle + forget_objects_batch on persistent assets.
        serialize::SerializedFile* sf = assets::db().file("sharedassets0.assets");
        auto* origin_probe = new render::Texture2D();
        origin_probe->name = "OriginProbe";
        expect(!assets::has_handle(origin_probe), "fresh runtime object has_handle() is false");
        assets::adopt(assets::db().find(sf, 100), origin_probe);
        expect(assets::has_handle(origin_probe) && bool(assets::handle_of(origin_probe)),
               "adopted object has_handle() is true");
        assets::forget_objects_batch({origin_probe});
        expect(!assets::has_handle(origin_probe) && !assets::handle_of(origin_probe),
               "forget_objects_batch clears has_handle() and global origin entry");

        // Exercise resolve_live_object_ptrs on live + null + retired pointers.
        const intptr_t probe_ptrs[3] = {reinterpret_cast<intptr_t>(tex_keep), 0,
                                        reinterpret_cast<intptr_t>(origin_probe)};
        retire_object(origin_probe);
        std::vector<Object*> resolved;
        resolve_live_object_ptrs(probe_ptrs, 3, resolved);
        expect(resolved.size() == 1 && resolved[0] == tex_keep,
               "resolve_live_object_ptrs returns only live non-destroyed objects");

        // Retire all dying assets inside the combined forget batches.
        {
            render::RenderForgetBatch rfb(true);
            AnimationForgetBatch afb(true);
            audio::ClipForgetBatch cfb(true);
            retire_object(sp1);
            retire_object(mat1);
            retire_object(mesh1);
            retire_object(tex1);
            retire_object(tex2);
            retire_object(rt1);
            retire_object(clip1);
            retire_object(ctrl1);
            retire_object(aclip1);
        }
        flush_graveyard();

        const auto* pm_main = mat_keep->props.find(prop_main);
        const auto* pm_aux = mat_keep->props.find(prop_aux);
        expect(pm_main && pm_main->texture() == nullptr && pm_aux && pm_aux->texture() == tex_keep,
               "RenderForgetBatch clears retired Texture from Material::props while keeping live Texture");
        const auto* gp_main = render::global_properties().find(prop_main);
        expect(gp_main && gp_main->texture() == nullptr,
               "RenderForgetBatch clears retired Texture from global_properties");
        const auto* mpb_main = mpb->props.find(prop_main);
        const auto* mpb_aux = mpb->props.find(prop_aux);
        expect(mpb_main && mpb_main->texture() == nullptr && mpb_aux && mpb_aux->texture() == tex_keep,
               "RenderForgetBatch clears retired Texture from MaterialPropertyBlock");
        expect(cam->target_texture == nullptr, "RenderForgetBatch clears retired RenderTexture from Camera");
        expect(sp_keep->texture == nullptr && sp_keep->alpha_texture == nullptr &&
                   sp_keep->secondary_textures.size() == 2 && sp_keep->secondary_textures[0].texture == nullptr &&
                   sp_keep->secondary_textures[1].texture == tex_keep,
               "RenderForgetBatch clears retired Textures from surviving Sprite");
        const auto* sr_pb = sr->property_block_if_any() ? sr->property_block_if_any()->find(prop_main) : nullptr;
        expect(sr->sprite == nullptr && sr->shared_material(0) == nullptr && sr->shared_material(1) == mat_keep &&
                   sr_pb && sr_pb->texture() == nullptr,
               "RenderForgetBatch clears retired Sprite, Material, and property-block Texture from SpriteRenderer");
        expect(sm->sprite == nullptr && sm->shared_material(0) == nullptr,
               "RenderForgetBatch clears retired Sprite and Material from SpriteMask");
        expect(ss->sprites.size() == 2 && ss->sprites[0] == nullptr && ss->sprites[1] == sp_keep &&
                   ss->fill_texture == nullptr && ss->shared_material(0) == nullptr,
               "RenderForgetBatch clears retired Sprite, fill_texture, and Material from SpriteShapeRenderer");
        expect(mf->shared_mesh == nullptr && mf->instanced_mesh == mesh_keep,
               "RenderForgetBatch clears retired Mesh from MeshFilter while keeping live Mesh");
        expect(cr->data() && cr->data()->texture == nullptr && cr->data()->alpha_texture == nullptr &&
                   cr->data()->secondary_textures.size() == 2 && cr->data()->secondary_textures[0].texture == nullptr &&
                   cr->data()->secondary_textures[1].texture == tex_keep && cr->data()->materials.size() == 2 &&
                   cr->data()->materials[0] == nullptr && cr->data()->materials[1] == mat_keep &&
                   cr->data()->pop_materials.size() == 1 && cr->data()->pop_materials[0] == nullptr &&
                   cr->data()->source_mesh == nullptr,
               "RenderForgetBatch clears retired Textures, Materials, and Mesh from CanvasRenderer");
        expect(tm->sprites.size() == 2 && tm->sprites[0] == nullptr && tm->sprites[1] == sp_keep,
               "RenderForgetBatch clears retired Sprite from Tilemap");
        expect(ctrl_keep->clips.size() == 2 && ctrl_keep->clips[0] == nullptr && ctrl_keep->clips[1] == clip_keep &&
                   ov_keep->base_controller == nullptr && ov_keep->overrides.size() == 1 &&
                   ov_keep->overrides[0].first == clip_keep && anim->controller == nullptr,
               "AnimationForgetBatch clears retired AnimationClip and RuntimeAnimatorController from all holders");
        expect(asrc->clip == nullptr, "audio::ClipForgetBatch clears retired AudioClip from AudioSource");

        render::destroy_property_block_for_test(mpb);
        render::global_properties().clear();
        Object* cleanup[] = {asrc, anim, ov_keep, ctrl_keep, clip_keep, aclip_keep, tm, cr, mf, ss, sm, sr, sp_keep,
                             mesh_keep, mat_keep, cam, tex_keep};
        for (Object* o : cleanup) retire_object(o);
        flush_graveyard();
    }

    // 11. ManagedRefScanSession / RefScanPlan exact parity with legacy RefScanner:
    //     zero-ref classes, inheritance, 2-level nested structs, sealed & effectively-sealed classes, unsealed base
    //     holding a polymorphic subclass with ObjectRef, acyclic 1-field wrapper chain, cyclic class with min_depth
    //     tracking across two MonoBehaviours, arrays/Lists (empty, partial, polymorphic), and >512 batch flush.
    {
        struct FCls;
        struct FType {
            int type_enum = 0;
            FCls* klass = nullptr;
        };
        struct FField {
            const char* name = "";
            const FType* type = nullptr;
            size_t offset = 0;
            int flags = kFieldPublic;
        };
        struct FCls {
            const char* ns = "";
            const char* name = "";
            FCls* parent = nullptr;
            FCls* elem = nullptr;
            int flags = 0;
            int instance_size = 64;
            int elem_size = int(sizeof(void*));
            bool valuetype = false;
            std::vector<FField> fields{};
            FType type{};
            FCls(const char* ns_, const char* name_, FCls* parent_, FCls* elem_, int flags_, int inst_sz,
                 int elem_sz = int(sizeof(void*)), bool vt = false)
                : ns(ns_),
                  name(name_),
                  parent(parent_),
                  elem(elem_),
                  flags(flags_),
                  instance_size(inst_sz),
                  elem_size(elem_sz),
                  valuetype(vt) {}
        };
        struct FArray {
            FCls* klass = nullptr;
            uintptr_t length = 0;
            std::vector<uint8_t> data;
        };
        struct FObj {
            FCls* klass = nullptr;
            std::vector<uint8_t> bytes;
        };

        static std::vector<FCls*> s_classes;
        static std::unordered_map<const void*, FCls*> s_obj_cls;
        static std::unordered_map<const void*, FArray*> s_arr_map;
        static int s_dom = 1, s_asm = 1, s_img = 1;
        s_classes.clear();
        s_obj_cls.clear();
        s_arr_map.clear();

        auto reg_cls = [&](FCls& c, int type_enum) {
            c.type = {type_enum, &c};
            s_classes.push_back(&c);
        };

        constexpr int kSer = kTypeSerializable;
        constexpr int kSerSealed = kTypeSerializable | 0x0100;

        static FCls c_sys_obj{"System", "Object", nullptr, nullptr, 0, 16};
        static FCls c_sys_int{"System", "Int32", &c_sys_obj, nullptr, kSerSealed, 20, 4, true};
        static FCls c_u_obj{"UnityEngine", "Object", &c_sys_obj, nullptr, 0, 24};
        static FCls c_u_mb{"UnityEngine", "MonoBehaviour", &c_u_obj, nullptr, 0, 24};
        static FCls c_u_tex{"UnityEngine", "Texture2D", &c_u_obj, nullptr, 0, 24};
        static FCls c_u_sf{"UnityEngine", "SerializeField", &c_sys_obj, nullptr, 0, 16};
        static FCls c_u_sr{"UnityEngine", "SerializeReference", &c_sys_obj, nullptr, 0, 16};
        static FCls c_u_so{"UnityEngine", "ScriptableObject", &c_u_obj, nullptr, 0, 24};
        static FCls c_u_cb{"UnityEngine", "ISerializationCallbackReceiver", nullptr, nullptr, 0x20, 16};

        // Zero-ref classes/structs: sealed, effectively-sealed (no subclass in domain), and nested struct.
        static FCls c_zero_struct{"Game", "ZeroStruct", &c_sys_obj, nullptr, kSerSealed, 24, 8, true};
        static FCls c_sealed_zero{"Game", "SealedZero", &c_sys_obj, nullptr, kSerSealed, 32};
        static FCls c_eff_sealed_zero{"Game", "EffSealedZero", &c_sys_obj, nullptr, kSer, 32};
        static FCls c_zero_mb{"Game", "ZeroMB", &c_u_mb, nullptr, 0, 64};

        // 2-level nested struct containing an ObjectRef (unboxed layout: offset >= 16 header).
        static FCls c_inner_struct{"Game", "InnerStruct", &c_sys_obj, nullptr, kSerSealed, 24, int(sizeof(void*)), true};
        static FCls c_outer_struct{"Game", "OuterStruct", &c_sys_obj, nullptr, kSerSealed, 32, int(sizeof(void*)) + 8, true};

        // Unsealed zero-ref base with a derived subclass that DOES hold an ObjectRef!
        static FCls c_poly_base{"Game", "PolyBase", &c_sys_obj, nullptr, kSer, 32};
        static FCls c_poly_sub{"Game", "PolySub", &c_poly_base, nullptr, kSer, 40};

        // Acyclic 1-field wrapper chain (like UnityEvent -> PersistentCallGroup -> ArgCache -> ObjectRef).
        static FCls c_arg_cache{"Game", "ArgCache", &c_sys_obj, nullptr, kSer, 32};
        static FCls c_call_group{"Game", "CallGroup", &c_sys_obj, nullptr, kSer, 32};
        static FCls c_event_wrap{"Game", "EventWrap", &c_sys_obj, nullptr, kSer, 32};

        // Cyclic class node (Node -> next: Node, target: Texture2D).
        static FCls c_cycle_node{"Game", "CycleNode", &c_sys_obj, nullptr, kSer, 40};

        // Arrays & Lists.
        static FCls c_int_arr{"System", "Int32[]", &c_sys_obj, &c_sys_int, 0, 32, 4};
        static FCls c_tex_arr{"UnityEngine", "Texture2D[]", &c_sys_obj, &c_u_tex, 0, 32, int(sizeof(void*))};
        static FCls c_inner_arr{"Game", "InnerStruct[]", &c_sys_obj, &c_inner_struct, 0, 32, int(sizeof(void*))};
        static FCls c_poly_arr{"Game", "PolyBase[]", &c_sys_obj, &c_poly_base, 0, 32, int(sizeof(void*))};
        static FCls c_eff_arr{"Game", "EffSealedZero[]", &c_sys_obj, &c_eff_sealed_zero, 0, 32, int(sizeof(void*))};
        static FCls c_list_tex{"System.Collections.Generic", "List`1", &c_sys_obj, nullptr, 0, 40};
        static FCls c_list_poly{"System.Collections.Generic", "List`1", &c_sys_obj, nullptr, 0, 40};
        static FCls c_list_eff{"System.Collections.Generic", "List`1", &c_sys_obj, nullptr, 0, 40};

        // Base & Derived MonoBehaviours.
        static FCls c_base_mb{"Game", "BaseMB", &c_u_mb, nullptr, 0, 32};
        static FCls c_derived_mb{"Game", "DerivedMB", &c_base_mb, nullptr, 0, 160};
        static FCls c_depth_mb{"Game", "DepthMB", &c_u_mb, nullptr, 0, 32};

        reg_cls(c_sys_obj, IL2CPP_TYPE_CLASS);
        reg_cls(c_sys_int, IL2CPP_TYPE_I4);
        reg_cls(c_u_obj, IL2CPP_TYPE_CLASS);
        reg_cls(c_u_mb, IL2CPP_TYPE_CLASS);
        reg_cls(c_u_tex, IL2CPP_TYPE_CLASS);
        reg_cls(c_u_sf, IL2CPP_TYPE_CLASS);
        reg_cls(c_u_sr, IL2CPP_TYPE_CLASS);
        reg_cls(c_u_so, IL2CPP_TYPE_CLASS);
        reg_cls(c_u_cb, IL2CPP_TYPE_CLASS);
        reg_cls(c_zero_struct, IL2CPP_TYPE_VALUETYPE);
        reg_cls(c_sealed_zero, IL2CPP_TYPE_CLASS);
        reg_cls(c_eff_sealed_zero, IL2CPP_TYPE_CLASS);
        reg_cls(c_zero_mb, IL2CPP_TYPE_CLASS);
        reg_cls(c_inner_struct, IL2CPP_TYPE_VALUETYPE);
        reg_cls(c_outer_struct, IL2CPP_TYPE_VALUETYPE);
        reg_cls(c_poly_base, IL2CPP_TYPE_CLASS);
        reg_cls(c_poly_sub, IL2CPP_TYPE_CLASS);
        reg_cls(c_arg_cache, IL2CPP_TYPE_CLASS);
        reg_cls(c_call_group, IL2CPP_TYPE_CLASS);
        reg_cls(c_event_wrap, IL2CPP_TYPE_CLASS);
        reg_cls(c_cycle_node, IL2CPP_TYPE_CLASS);
        reg_cls(c_int_arr, IL2CPP_TYPE_SZARRAY);
        reg_cls(c_tex_arr, IL2CPP_TYPE_SZARRAY);
        reg_cls(c_inner_arr, IL2CPP_TYPE_SZARRAY);
        reg_cls(c_poly_arr, IL2CPP_TYPE_SZARRAY);
        reg_cls(c_eff_arr, IL2CPP_TYPE_SZARRAY);
        reg_cls(c_list_tex, IL2CPP_TYPE_GENERICINST);
        reg_cls(c_list_poly, IL2CPP_TYPE_GENERICINST);
        reg_cls(c_list_eff, IL2CPP_TYPE_GENERICINST);
        reg_cls(c_base_mb, IL2CPP_TYPE_CLASS);
        reg_cls(c_derived_mb, IL2CPP_TYPE_CLASS);
        reg_cls(c_depth_mb, IL2CPP_TYPE_CLASS);

        c_zero_struct.fields = {{"x", &c_sys_int.type, 16, kFieldPublic}};
        c_sealed_zero.fields = {{"x", &c_sys_int.type, 16, kFieldPublic},
                                {"self", &c_sealed_zero.type, 24, kFieldPublic}};
        c_eff_sealed_zero.fields = {{"x", &c_sys_int.type, 16, kFieldPublic}};
        c_zero_mb.fields = {{"x", &c_sys_int.type, 16, kFieldPublic},
                            {"zs", &c_zero_struct.type, 24, kFieldPublic},
                            {"sz", &c_sealed_zero.type, 32, kFieldPublic},
                            {"ez", &c_eff_sealed_zero.type, 40, kFieldPublic},
                            {"ia", &c_int_arr.type, 48, kFieldPublic},
                            {"le", &c_list_eff.type, 56, kFieldPublic}};

        c_inner_struct.fields = {{"tex", &c_u_tex.type, 16, kFieldPublic}};
        c_outer_struct.fields = {{"tag", &c_sys_int.type, 16, kFieldPublic},
                                 {"inner", &c_inner_struct.type, 24, kFieldPublic}};

        c_poly_base.fields = {{"x", &c_sys_int.type, 16, kFieldPublic}};
        c_poly_sub.fields = {{"tex", &c_u_tex.type, 24, kFieldPublic}};

        c_arg_cache.fields = {{"target", &c_u_tex.type, 16, kFieldPublic}};
        c_call_group.fields = {{"arg", &c_arg_cache.type, 16, kFieldPublic}};
        c_event_wrap.fields = {{"group", &c_call_group.type, 16, kFieldPublic}};

        c_cycle_node.fields = {{"next", &c_cycle_node.type, 16, kFieldPublic},
                               {"tex", &c_u_tex.type, 24, kFieldPublic}};

        c_list_tex.fields = {{"_items", &c_tex_arr.type, 16, kFieldPublic},
                             {"_size", &c_sys_int.type, 24, kFieldPublic}};
        c_list_poly.fields = {{"_items", &c_poly_arr.type, 16, kFieldPublic},
                              {"_size", &c_sys_int.type, 24, kFieldPublic}};
        c_list_eff.fields = {{"_items", &c_eff_arr.type, 16, kFieldPublic},
                             {"_size", &c_sys_int.type, 24, kFieldPublic}};

        c_base_mb.fields = {{"baseTex", &c_u_tex.type, 16, kFieldPublic}};
        c_derived_mb.fields = {{"outer", &c_outer_struct.type, 24, kFieldPublic},      // 24..39 (inner.tex at 32)
                               {"polyExact", &c_poly_base.type, 40, kFieldPublic},
                               {"polyDerived", &c_poly_base.type, 48, kFieldPublic},
                               {"ev", &c_event_wrap.type, 56, kFieldPublic},
                               {"cycle", &c_cycle_node.type, 64, kFieldPublic},
                               {"texArr", &c_tex_arr.type, 72, kFieldPublic},
                               {"structArr", &c_inner_arr.type, 80, kFieldPublic},
                               {"polyList", &c_list_poly.type, 88, kFieldPublic},
                               {"texList", &c_list_tex.type, 96, kFieldPublic},
                               {"effList", &c_list_eff.type, 104, kFieldPublic}};
        c_depth_mb.fields = {{"head", &c_cycle_node.type, 16, kFieldPublic}};

        // Wire mock il2cpp reflection hooks for managed_fields.cpp.
        il2cpp::il2cpp_domain_get = []() -> Il2CppDomain* { return reinterpret_cast<Il2CppDomain*>(&s_dom); };
        il2cpp::il2cpp_domain_get_assemblies = [](const Il2CppDomain*, size_t* n) -> const Il2CppAssembly** {
            static const Il2CppAssembly* list[1] = {reinterpret_cast<const Il2CppAssembly*>(&s_asm)};
            *n = 1;
            return list;
        };
        il2cpp::il2cpp_assembly_get_image = [](const Il2CppAssembly*) -> const Il2CppImage* {
            return reinterpret_cast<const Il2CppImage*>(&s_img);
        };
        il2cpp::il2cpp_image_get_name = [](const Il2CppImage*) { return "Test.dll"; };
        il2cpp::il2cpp_image_get_class_count = [](const Il2CppImage*) { return s_classes.size(); };
        il2cpp::il2cpp_image_get_class = [](const Il2CppImage*, size_t i) -> const Il2CppClass* {
            return i < s_classes.size() ? reinterpret_cast<const Il2CppClass*>(s_classes[i]) : nullptr;
        };
        il2cpp::il2cpp_class_from_name = [](const Il2CppImage*, const char* ns, const char* name) -> Il2CppClass* {
            for (FCls* c : s_classes) {
                if (std::strcmp(c->ns, ns ? ns : "") == 0 && std::strcmp(c->name, name ? name : "") == 0)
                    return reinterpret_cast<Il2CppClass*>(c);
            }
            return nullptr;
        };
        il2cpp::il2cpp_class_get_image = [](Il2CppClass*) -> const Il2CppImage* {
            return reinterpret_cast<const Il2CppImage*>(&s_img);
        };
        il2cpp::il2cpp_class_from_type = [](const Il2CppType* t) -> Il2CppClass* {
            return t ? reinterpret_cast<Il2CppClass*>(reinterpret_cast<const FType*>(t)->klass) : nullptr;
        };
        il2cpp::il2cpp_class_get_type = [](Il2CppClass* k) -> const Il2CppType* {
            return k ? reinterpret_cast<const Il2CppType*>(&reinterpret_cast<FCls*>(k)->type) : nullptr;
        };
        il2cpp::il2cpp_type_get_type = [](const Il2CppType* t) -> int {
            return t ? reinterpret_cast<const FType*>(t)->type_enum : 0;
        };
        il2cpp::il2cpp_class_get_name = [](Il2CppClass* k) { return k ? reinterpret_cast<FCls*>(k)->name : ""; };
        il2cpp::il2cpp_class_get_namespace = [](Il2CppClass* k) { return k ? reinterpret_cast<FCls*>(k)->ns : ""; };
        il2cpp::il2cpp_class_get_parent = [](Il2CppClass* k) -> Il2CppClass* {
            return k ? reinterpret_cast<Il2CppClass*>(reinterpret_cast<FCls*>(k)->parent) : nullptr;
        };
        il2cpp::il2cpp_class_is_subclass_of = [](Il2CppClass* k, Il2CppClass* base, bool) -> bool {
            for (FCls* cur = reinterpret_cast<FCls*>(k); cur; cur = cur->parent)
                if (cur == reinterpret_cast<FCls*>(base)) return true;
            return false;
        };
        il2cpp::il2cpp_class_get_declaring_type = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
        il2cpp::il2cpp_class_get_flags = [](const Il2CppClass* k) -> int {
            return k ? reinterpret_cast<const FCls*>(k)->flags : 0;
        };
        il2cpp::il2cpp_class_is_abstract = [](const Il2CppClass*) { return false; };
        il2cpp::il2cpp_class_is_valuetype = [](const Il2CppClass* k) {
            return k && reinterpret_cast<const FCls*>(k)->valuetype;
        };
        il2cpp::il2cpp_class_is_enum = [](const Il2CppClass*) { return false; };
        il2cpp::il2cpp_class_get_element_class = [](Il2CppClass* k) -> Il2CppClass* {
            return k ? reinterpret_cast<Il2CppClass*>(reinterpret_cast<FCls*>(k)->elem) : nullptr;
        };
        il2cpp::il2cpp_class_instance_size = [](Il2CppClass* k) -> int32_t {
            return k ? reinterpret_cast<FCls*>(k)->instance_size : 16;
        };
        il2cpp::il2cpp_class_array_element_size = [](const Il2CppClass* k) -> int32_t {
            return k ? reinterpret_cast<const FCls*>(k)->elem_size : int32_t(sizeof(void*));
        };
        il2cpp::il2cpp_class_get_method_from_name = [](Il2CppClass*, const char*, int) -> const MethodInfo* {
            return nullptr;
        };
        il2cpp::il2cpp_class_get_fields = [](Il2CppClass* k, void** iter) -> FieldInfo* {
            auto* c = reinterpret_cast<FCls*>(k);
            size_t idx = *iter ? reinterpret_cast<uintptr_t>(*iter) : 0;
            if (!c || idx >= c->fields.size()) return nullptr;
            *iter = reinterpret_cast<void*>(idx + 1);
            return reinterpret_cast<FieldInfo*>(&c->fields[idx]);
        };
        il2cpp::il2cpp_class_get_field_from_name = [](Il2CppClass* k, const char* name) -> FieldInfo* {
            auto* c = reinterpret_cast<FCls*>(k);
            if (!c || !name) return nullptr;
            for (FField& f : c->fields)
                if (std::strcmp(f.name, name) == 0) return reinterpret_cast<FieldInfo*>(&f);
            return nullptr;
        };
        il2cpp::il2cpp_field_get_name = [](FieldInfo* f) { return reinterpret_cast<FField*>(f)->name; };
        il2cpp::il2cpp_field_get_type = [](FieldInfo* f) -> const Il2CppType* {
            return reinterpret_cast<const Il2CppType*>(reinterpret_cast<FField*>(f)->type);
        };
        il2cpp::il2cpp_field_get_offset = [](FieldInfo* f) { return reinterpret_cast<FField*>(f)->offset; };
        il2cpp::il2cpp_field_get_flags = [](FieldInfo* f) { return reinterpret_cast<FField*>(f)->flags; };
        il2cpp::il2cpp_field_has_attribute = [](FieldInfo*, Il2CppClass*) { return false; };
        il2cpp::il2cpp_object_get_class = [](Il2CppObject* o) -> Il2CppClass* {
            auto it = s_obj_cls.find(o);
            return it != s_obj_cls.end() ? reinterpret_cast<Il2CppClass*>(it->second) : nullptr;
        };
        il2cpp::il2cpp_array_length = [](Il2CppArray* a) -> uint32_t {
            auto it = s_arr_map.find(a);
            return it != s_arr_map.end() ? uint32_t(it->second->length) : 0u;
        };
        il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* a) -> void* {
            auto it = s_arr_map.find(a);
            return it != s_arr_map.end() ? it->second->data.data() : nullptr;
        };
        managed::classes.object = reinterpret_cast<Il2CppClass*>(&c_u_obj);
        managed::classes.mono_behaviour = reinterpret_cast<Il2CppClass*>(&c_u_mb);

        std::vector<std::unique_ptr<FObj>> owned_objs;
        std::vector<std::unique_ptr<FArray>> owned_arrs;
        auto make_obj = [&](FCls* k, size_t sz) -> Il2CppObject* {
            auto o = std::make_unique<FObj>();
            o->klass = k;
            o->bytes.assign(sz, 0);
            void* raw = o->bytes.data();
            s_obj_cls[raw] = k;
            owned_objs.push_back(std::move(o));
            return reinterpret_cast<Il2CppObject*>(raw);
        };
        auto make_wrapper = [&](Object* nat) -> Il2CppObject* {
            Il2CppObject* w = make_obj(&c_u_tex, 32);
            managed::set_cached_ptr(w, nat);
            return w;
        };
        auto make_arr = [&](FCls* k, size_t len, size_t stride) -> Il2CppArray* {
            auto a = std::make_unique<FArray>();
            a->klass = k;
            a->length = len;
            a->data.assign(len * stride, 0);
            FArray* raw = a.get();
            s_arr_map[raw] = raw;
            s_obj_cls[raw] = k;
            owned_arrs.push_back(std::move(a));
            return reinterpret_cast<Il2CppArray*>(raw);
        };
        auto put_ptr = [](Il2CppObject* o, size_t off, const void* p) {
            std::memcpy(reinterpret_cast<uint8_t*>(o) + off, &p, sizeof p);
        };
        auto put_i32 = [](Il2CppObject* o, size_t off, int32_t v) {
            std::memcpy(reinterpret_cast<uint8_t*>(o) + off, &v, sizeof v);
        };

        // Exercise the parent-only backend through the real asset cache.
        {
            static FCls controller{"UnityEngine", "RuntimeAnimatorController", &c_u_obj, nullptr, 0, 24};
            static FCls over{"UnityEngine", "AnimatorOverrideController", &controller, nullptr, 0, 24};
            static FCls holder{"Test", "ControllerHolder", &c_u_mb, nullptr, 0, 40};
            for (auto* cls : {&controller, &over, &holder}) reg_cls(*cls, IL2CPP_TYPE_CLASS);
            holder.fields = {{"controller", &controller.type, 24}, {"texture", &c_u_tex.type, 32}};
            auto* file = assets::db().file("sharedassets0.assets");
            auto* asset = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
            asset->name = "Override";
            assets::adopt(assets::db().find(file, 221), asset);
            il2cpp::il2cpp_gc_wbarrier_set_field = mock_wbarrier;
            auto* wrapper = make_obj(&over, 24);
            managed::bind_wrapper(asset, wrapper);
            auto* instance = make_obj(&holder, 40);
            const auto subclass = il2cpp::il2cpp_class_is_subclass_of;
            il2cpp::il2cpp_class_is_subclass_of = nullptr;
            std::vector<uint8_t> data;
            for (int i = 0; i < 2; ++i) {
                push_le32(data, 0);
                push_le64(data, 221);
            }
            auto result = assets::read_managed_fields(instance, reinterpret_cast<Il2CppClass*>(&holder),
                                                      data.data(), data.size(), file, "ControllerHolder");
            il2cpp::il2cpp_class_is_subclass_of = subclass;
            auto** fields = reinterpret_cast<Il2CppObject**>(reinterpret_cast<uint8_t*>(instance) + 24);
            expect(result.complete && fields[0] == wrapper && !fields[1],
                   "override PPtr accepted as RuntimeAnimatorController and rejected as Texture2D");
            assets::forget_object(asset);
            retire_object(asset);
            flush_graveyard();
            il2cpp::il2cpp_gc_wbarrier_set_field = nullptr;
        }

        // Create native Texture2D targets.
        std::vector<render::Texture2D*> texs;
        for (int i = 0; i < 600; i++) texs.push_back(new render::Texture2D());

        // Build ZeroMB (no object refs anywhere, even with non-null sealed/effectively-sealed/int[]/List).
        Il2CppObject* zero_mb = make_obj(&c_zero_mb, 64);
        Il2CppObject* sz_inst = make_obj(&c_sealed_zero, 32);
        put_ptr(sz_inst, 24, sz_inst);  // cycle of sealed zero-ref class!
        Il2CppObject* ez_inst = make_obj(&c_eff_sealed_zero, 32);
        Il2CppArray* int_arr = make_arr(&c_int_arr, 4, 4);
        Il2CppObject* eff_list = make_obj(&c_list_eff, 40);
        Il2CppArray* eff_arr = make_arr(&c_eff_arr, 2, sizeof(void*));
        std::memcpy(s_arr_map[eff_arr]->data.data(), &ez_inst, sizeof(void*));
        put_ptr(eff_list, 16, eff_arr);
        put_i32(eff_list, 24, 2);
        put_ptr(zero_mb, 32, sz_inst);
        put_ptr(zero_mb, 40, ez_inst);
        put_ptr(zero_mb, 48, int_arr);
        put_ptr(zero_mb, 56, eff_list);

        // Build DerivedMB covering every case (plus >512 refs in texArr for batch flush!).
        Il2CppObject* dmb = make_obj(&c_derived_mb, 160);
        put_ptr(dmb, 16, make_wrapper(texs[0]));  // baseTex (inherited)
        put_ptr(dmb, 32, make_wrapper(texs[1]));  // outer.inner.tex (2-level nested struct!)
        Il2CppObject* poly_exact = make_obj(&c_poly_base, 32);
        Il2CppObject* poly_sub = make_obj(&c_poly_sub, 40);
        put_ptr(poly_sub, 24, make_wrapper(texs[2]));
        put_ptr(dmb, 40, poly_exact);
        put_ptr(dmb, 48, poly_sub);

        // Acyclic 1-field wrapper chain -> texs[3]
        Il2CppObject* arg_c = make_obj(&c_arg_cache, 32);
        put_ptr(arg_c, 16, make_wrapper(texs[3]));
        Il2CppObject* cg = make_obj(&c_call_group, 32);
        put_ptr(cg, 16, arg_c);
        Il2CppObject* ev = make_obj(&c_event_wrap, 32);
        put_ptr(ev, 16, cg);
        put_ptr(dmb, 56, ev);

        // Cyclic class graph: n1 -> n2 -> n1, with texs[4] on n2
        Il2CppObject* n1 = make_obj(&c_cycle_node, 40);
        Il2CppObject* n2 = make_obj(&c_cycle_node, 40);
        put_ptr(n1, 16, n2);
        put_ptr(n2, 16, n1);
        put_ptr(n2, 24, make_wrapper(texs[4]));
        put_ptr(dmb, 64, n1);

        // Texture2D[] with 550 elements (triggers batch flush threshold 512!)
        Il2CppArray* t_arr = make_arr(&c_tex_arr, 550, sizeof(void*));
        for (int i = 0; i < 550; i++) {
            Il2CppObject* w = (i == 10) ? nullptr : make_wrapper(texs[20 + i]);
            std::memcpy(s_arr_map[t_arr]->data.data() + size_t(i) * sizeof(void*), &w, sizeof(void*));
        }
        put_ptr(dmb, 72, t_arr);

        // InnerStruct[] -> texs[5], texs[6]
        Il2CppArray* st_arr = make_arr(&c_inner_arr, 2, sizeof(void*));
        Il2CppObject* sw0 = make_wrapper(texs[5]);
        Il2CppObject* sw1 = make_wrapper(texs[6]);
        std::memcpy(s_arr_map[st_arr]->data.data(), &sw0, sizeof(void*));
        std::memcpy(s_arr_map[st_arr]->data.data() + sizeof(void*), &sw1, sizeof(void*));
        put_ptr(dmb, 80, st_arr);

        // List<PolyBase> with _size = 2 < _items.Length = 3 (slot 2 past _size MUST NOT be scanned!)
        Il2CppObject* plist = make_obj(&c_list_poly, 40);
        Il2CppArray* parr = make_arr(&c_poly_arr, 3, sizeof(void*));
        Il2CppObject* psub2 = make_obj(&c_poly_sub, 40);
        put_ptr(psub2, 24, make_wrapper(texs[7]));
        Il2CppObject* psub_past = make_obj(&c_poly_sub, 40);
        put_ptr(psub_past, 24, make_wrapper(texs[8]));  // past _size -> must NOT be found!
        std::memcpy(s_arr_map[parr]->data.data() + 0 * sizeof(void*), &poly_exact, sizeof(void*));
        std::memcpy(s_arr_map[parr]->data.data() + 1 * sizeof(void*), &psub2, sizeof(void*));
        std::memcpy(s_arr_map[parr]->data.data() + 2 * sizeof(void*), &psub_past, sizeof(void*));
        put_ptr(plist, 16, parr);
        put_i32(plist, 24, 2);
        put_ptr(dmb, 88, plist);

        // List<Texture2D> -> texs[9]
        Il2CppObject* tlist = make_obj(&c_list_tex, 40);
        Il2CppArray* tlist_arr = make_arr(&c_tex_arr, 2, sizeof(void*));
        Il2CppObject* tw9 = make_wrapper(texs[9]);
        Il2CppObject* tw_past = make_wrapper(texs[10]);  // past _size -> must NOT be found!
        std::memcpy(s_arr_map[tlist_arr]->data.data() + 0 * sizeof(void*), &tw9, sizeof(void*));
        std::memcpy(s_arr_map[tlist_arr]->data.data() + 1 * sizeof(void*), &tw_past, sizeof(void*));
        put_ptr(tlist, 16, tlist_arr);
        put_i32(tlist, 24, 1);
        put_ptr(dmb, 96, tlist);
        put_ptr(dmb, 104, eff_list);

        // Min-depth tracking test across two MonoBehaviours in one ManagedRefScanSession:
        // Chain of 11 CycleNodes: chain[0] -> ... -> chain[10] (texs[11] is on chain[10]).
        // depth_mb_a points at chain[0] (reaches chain[9] at depth 9, cuts off chain[10] at depth 10).
        // depth_mb_b points at chain[8] (reaches chain[9] at depth 1 < 9, MUST re-enter chain[9] and find texs[11]!).
        std::vector<Il2CppObject*> chain;
        for (int i = 0; i < 11; i++) chain.push_back(make_obj(&c_cycle_node, 40));
        for (int i = 0; i < 10; i++) put_ptr(chain[size_t(i)], 16, chain[size_t(i + 1)]);
        put_ptr(chain[10], 24, make_wrapper(texs[11]));
        Il2CppObject* depth_mb_a = make_obj(&c_depth_mb, 32);
        Il2CppObject* depth_mb_b = make_obj(&c_depth_mb, 32);
        put_ptr(depth_mb_a, 16, chain[0]);
        put_ptr(depth_mb_b, 16, chain[8]);

        auto run_scan = [&](int mode, bool use_session) {
            assets::set_fast_ref_scan_for_test(mode);
            std::unordered_set<Object*> found;
            auto cb = [](Object* o, void* ctx) { static_cast<std::unordered_set<Object*>*>(ctx)->insert(o); };
            if (use_session) {
                assets::ManagedRefScanSession sess;
                sess.scan(zero_mb, reinterpret_cast<Il2CppClass*>(&c_zero_mb), cb, &found);
                sess.scan(dmb, reinterpret_cast<Il2CppClass*>(&c_derived_mb), cb, &found);
                sess.scan(depth_mb_a, reinterpret_cast<Il2CppClass*>(&c_depth_mb), cb, &found);
                sess.scan(depth_mb_b, reinterpret_cast<Il2CppClass*>(&c_depth_mb), cb, &found);
                sess.flush(cb, &found);
            } else {
                assets::for_each_managed_object_ref(zero_mb, reinterpret_cast<Il2CppClass*>(&c_zero_mb), cb, &found);
                assets::for_each_managed_object_ref(dmb, reinterpret_cast<Il2CppClass*>(&c_derived_mb), cb, &found);
                assets::for_each_managed_object_ref(depth_mb_a, reinterpret_cast<Il2CppClass*>(&c_depth_mb), cb, &found);
                assets::for_each_managed_object_ref(depth_mb_b, reinterpret_cast<Il2CppClass*>(&c_depth_mb), cb, &found);
            }
            assets::set_fast_ref_scan_for_test(-1);
            return found;
        };

        const auto legacy_refs = run_scan(0, false);
        const auto fast_single_refs = run_scan(1, false);
        const auto fast_session_refs = run_scan(1, true);

        expect(fast_single_refs == legacy_refs,
               "for_each_managed_object_ref fast RefScanPlan matches legacy RefScanner exactly");
        expect(fast_session_refs == legacy_refs,
               "ManagedRefScanSession (shared visited + min_depth + batched resolve) matches legacy RefScanner exactly");
        expect(legacy_refs.count(texs[0]) && legacy_refs.count(texs[1]) && legacy_refs.count(texs[2]) &&
                   legacy_refs.count(texs[3]) && legacy_refs.count(texs[4]) && legacy_refs.count(texs[5]) &&
                   legacy_refs.count(texs[6]) && legacy_refs.count(texs[7]) && legacy_refs.count(texs[9]) &&
                   legacy_refs.count(texs[11]) && !legacy_refs.count(texs[8]) && !legacy_refs.count(texs[10]) &&
                   legacy_refs.size() == 10 + 549,
               "RefScanPlan finds inherited, nested struct, polymorphic subclass, acyclic chain, cyclic min_depth, "
               "array/list, and >512 batch refs while skipping elements past List._size");

        // Zero-ref class returns empty on both paths.
        {
            std::vector<Object*> z0, z1;
            assets::set_fast_ref_scan_for_test(0);
            assets::collect_managed_object_refs(zero_mb, reinterpret_cast<Il2CppClass*>(&c_zero_mb), z0);
            assets::set_fast_ref_scan_for_test(1);
            assets::collect_managed_object_refs(zero_mb, reinterpret_cast<Il2CppClass*>(&c_zero_mb), z1);
            assets::set_fast_ref_scan_for_test(-1);
            expect(z0.empty() && z1.empty(), "zero-ref MonoBehaviour yields 0 refs on both legacy and fast paths");
        }

        for (render::Texture2D* t : texs) retire_object(t);
        flush_graveyard();
        managed::classes.object = nullptr;
        managed::classes.mono_behaviour = nullptr;
        il2cpp::il2cpp_domain_get = nullptr;
        il2cpp::il2cpp_domain_get_assemblies = nullptr;
        il2cpp::il2cpp_assembly_get_image = nullptr;
        il2cpp::il2cpp_image_get_name = nullptr;
        il2cpp::il2cpp_image_get_class_count = nullptr;
        il2cpp::il2cpp_image_get_class = nullptr;
        il2cpp::il2cpp_class_from_name = nullptr;
        il2cpp::il2cpp_class_get_image = nullptr;
        il2cpp::il2cpp_class_from_type = nullptr;
        il2cpp::il2cpp_class_get_type = nullptr;
        il2cpp::il2cpp_type_get_type = nullptr;
        il2cpp::il2cpp_class_get_name = nullptr;
        il2cpp::il2cpp_class_get_namespace = nullptr;
        il2cpp::il2cpp_class_get_parent = nullptr;
        il2cpp::il2cpp_class_is_subclass_of = nullptr;
        il2cpp::il2cpp_class_get_declaring_type = nullptr;
        il2cpp::il2cpp_class_get_flags = nullptr;
        il2cpp::il2cpp_class_is_abstract = nullptr;
        il2cpp::il2cpp_class_is_valuetype = nullptr;
        il2cpp::il2cpp_class_is_enum = nullptr;
        il2cpp::il2cpp_class_get_element_class = nullptr;
        il2cpp::il2cpp_class_instance_size = nullptr;
        il2cpp::il2cpp_class_array_element_size = nullptr;
        il2cpp::il2cpp_class_get_method_from_name = nullptr;
        il2cpp::il2cpp_class_get_fields = nullptr;
        il2cpp::il2cpp_class_get_field_from_name = nullptr;
        il2cpp::il2cpp_field_get_name = nullptr;
        il2cpp::il2cpp_field_get_type = nullptr;
        il2cpp::il2cpp_field_get_offset = nullptr;
        il2cpp::il2cpp_field_get_flags = nullptr;
        il2cpp::il2cpp_field_has_attribute = nullptr;
        il2cpp::il2cpp_object_get_class = nullptr;
        il2cpp::il2cpp_array_length = nullptr;
        il2cpp::il2cpp_array_data_ptr = nullptr;
    }

    render::set_device_for_test(nullptr);
    flush_graveyard();
    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
