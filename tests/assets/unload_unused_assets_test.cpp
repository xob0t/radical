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
#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "core/object.h"
#include "gfx/device.h"
#include "particles/particles.h"
#include "physics2d/physics2d.h"
#include "player/player.h"
#include "render/formats.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "render/sprite.h"
#include "render/tilemap.h"
#include "render/ui.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"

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
        {28, "Texture2D", &tex_nodes},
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

int main() {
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
        const int32_t s_standalone = player::add_empty_scene_for_test("StandaloneScene", {scene_standalone});

        // Unreferenced control asset MUST be unloaded.
        auto* unreferenced = new render::Texture2D();
        unreferenced->persistent_asset = true;
        const int32_t unref_id = unreferenced->instance_id;

        player::unload_unused_assets("test-reachability");
        expect(find_object(unref_id) == nullptr, "unreferenced sibling texture is unloaded");
        expect(!sr_tex->is_destroyed() && !sr_alpha->is_destroyed() && !sr_sec->is_destroyed() &&
                   !sr_mat_tex->is_destroyed() && !sr_pb_tex->is_destroyed() && !sr_mat->is_destroyed() &&
                   !sr_sp->is_destroyed(),
               "inactive scene SpriteRenderer keeps its Sprite, Textures, Material and PropertyBlock texture");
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
        const int32_t anim_tex_id = anim_tex->instance_id;
        const int32_t tm_prefab_tex_id = tm_prefab_tex->instance_id;
        const int32_t standalone_id = scene_standalone->instance_id;
        player::unload_scene_runtime(s_standalone);
        player::unload_scene_runtime(s_live);
        player::unload_unused_assets("test-after-scene-unload");
        expect(!find_object(sr_tex_id) && !find_object(anim_tex_id) && !find_object(tm_prefab_tex_id) &&
                   !find_object(standalone_id),
               "after unloading the scenes, previously referenced assets are unloaded");
        expect(!kept_shader->is_destroyed() && !kept_script->is_destroyed(),
               "Shader and MonoScript remain alive even after all scenes unload");
        retire_object(kept_shader);
        retire_object(kept_script);
        flush_graveyard();
    }

    // 4. Reloading from AssetDatabase after UnloadUnusedAssets() recreates fresh assets with identical pixels/text.
    {
        const fs::path root = fs::temp_directory_path() / "radical_unload_unused_assets_test";
        std::error_code ec;
        fs::remove_all(root, ec);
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
                        {300, 1, {}},    // serialized prefab GameObject handle for Test 7
                        {301, 114, {}},  // serialized prefab MonoBehaviour handle for Test 7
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

        // Clean up reloaded assets so subsequent tests start clean.
        player::unload_unused_assets("test-reload-cleanup");
        fs::remove_all(root, ec);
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

        player::load_empty_scene_for_test("SceneSingle", /*Single=*/0, nullptr);
        expect(find_object(tex_id) == nullptr, "LoadSceneMode.Single automatically runs UnloadUnusedAssets");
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

    // 8. Animator saved asset references (def_obj in runtime and released_timeline slots) survive UnloadUnusedAssets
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

        // Also exercise a released Timeline slot holding a saved sprite on a second Animator.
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
        anim::release_timeline(tl_anim, fake_director_id);
        expect(tl_anim->released_timeline != nullptr, "release_timeline moved TimelineRuntime to released_timeline");

        const int32_t sprite_a_id = sprite_a->instance_id;
        const int32_t tex_a_id = tex_a->instance_id;
        const int32_t sprite_tl_a_id = sprite_tl_a->instance_id;
        const int32_t tex_tl_a_id = tex_tl_a->instance_id;

        player::unload_unused_assets("test-animator-saved-refs");
        expect(find_object(sprite_a_id) == sprite_a && find_object(tex_a_id) == tex_a,
               "Animator runtime Slot::def_obj keeps sprite A and its Texture2D alive");
        expect(find_object(sprite_tl_a_id) == sprite_tl_a && find_object(tex_tl_a_id) == tex_tl_a,
               "Animator released_timeline Slot::def_obj keeps timeline default sprite and Texture2D alive");

        anim::write_defaults(animator);
        expect(sr->sprite == sprite_a, "write_defaults restores SpriteRenderer.sprite back to surviving sprite A");

        player::unload_scene_runtime(s_anim);
        player::unload_unused_assets("test-animator-saved-refs-cleanup");
        expect(find_object(sprite_a_id) == nullptr && find_object(sprite_tl_a_id) == nullptr,
               "after Animator scene unloads, previously saved sprites unload cleanly");
    }

    // 9. LoadSceneMode.Single runs UnloadUnusedAssets AFTER the incoming scene is loaded and registered as roots,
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

        const int32_t s_old = player::add_empty_scene_for_test("SceneOld");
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
            "SceneNew", /*Single=*/0,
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
        expect(s_new != 0, "LoadSceneMode.Single into SceneNew succeeds");
        expect(find_object(old_only_id) == nullptr, "old-scene-only Texture2D is unloaded on LoadSceneMode.Single");
        expect(find_object(shared_tex_id) == shared_tex && !shared_tex->is_destroyed(),
               "shared Texture2D referenced by incoming scene survives LoadSceneMode.Single without unloading");
        expect(find_object(shared_so_id) == shared_so && !shared_so->is_destroyed() &&
                   shared_so->name == "RuntimeMutatedState",
               "shared mutable ScriptableObject keeps its exact object identity and runtime state across Single load");

        player::unload_scene_runtime(s_new);
        player::unload_unused_assets("test-single-shared-cleanup");
        expect(find_object(shared_tex_id) == nullptr && find_object(shared_so_id) == nullptr,
               "shared assets unload once SceneNew is unloaded");
    }

    render::set_device_for_test(nullptr);
    flush_graveyard();
    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
