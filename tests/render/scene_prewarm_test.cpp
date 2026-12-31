// Scene-scoped texture and device working-set prewarming (render/scene_prewarm.h).
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <unordered_set>
#include <vector>

#include "animation/data.h"
#include "animation/objects.h"
#include "core/object.h"
#include "core/sha256.h"
#include "gfx/device.h"
#include "particles/particles.h"
#include "player/director.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/lightmap.h"
#include "render/material.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "render/scene_prewarm.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "render/texture_subst.h"
#include "render/texture_subst_manifest.h"
#include "render/tilemap.h"
#include "render/ui.h"
#include "scripting/icalls.h"
#include "serialize/serialized_file.h"
#include "test_assert.h"
#include "test_env.h"
#include "test_runner.h"

namespace {

using namespace radical;
using namespace radical::render;

int g_failures = 0;

void expect(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        g_failures++;
    }
}

struct DummyTex : gfx::Texture {
    bool ever_used = false;
    bool in_fast = true;
    std::unordered_set<const gfx::Texture*>* live_set = nullptr;
    ~DummyTex() override {
        if (live_set) live_set->erase(this);
    }
};
struct DummyBuf : gfx::Buffer {};
struct DummyProg : gfx::Program {};

class TrackingDevice final : public gfx::Device {
public:
    int textures_created = 0;
    int prewarm_calls = 0;
    size_t prewarm_bytes = 0;
    bool prewarm_before_first_texture = true;
    bool allow_prewarm = true;
    bool allow_inactive_prewarm = true;
    bool fail_create = false;
    bool reclaim_on_game_create = false;
    int game_create_reclaims = 0;
    int draw_calls = 0;
    bool saw_dangling_texture_bind = false;
    bool all_prewarm_fast_only = true;
    bool all_prewarm_no_reclaim = true;
    size_t max_single_prewarm_bytes = SIZE_MAX;
    std::vector<gfx::TextureDesc> created_descs;
    std::unordered_set<const gfx::Texture*> live_textures;
    std::vector<const gfx::Texture*> bound_textures;

    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& desc, const void*, size_t) override {
        if (reclaim_on_game_create && !desc.no_reclaim) {
            game_create_reclaims++;
            gfx::reclaim_memory(0);
        }
        if (fail_create) return nullptr;
        if (prewarm_calls == 0) prewarm_before_first_texture = false;
        if (!desc.fast_memory_only) all_prewarm_fast_only = false;
        if (!desc.no_reclaim) all_prewarm_no_reclaim = false;
        created_descs.push_back(desc);
        textures_created++;
        auto t = std::make_unique<DummyTex>();
        t->desc = desc;
        t->live_set = &live_textures;
        live_textures.insert(t.get());
        return t;
    }
    void update_texture(gfx::Texture*, int, const void*, size_t) override {}
    void generate_mips(gfx::Texture*) override {}
    std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind k, size_t sz, const void*, gfx::BufferUsage u) override {
        auto b = std::make_unique<DummyBuf>();
        b->kind = k;
        b->size = sz;
        b->usage = u;
        return b;
    }
    bool update_buffer(gfx::Buffer*, const void*, size_t) override { return true; }
    bool write_buffer(gfx::Buffer*, size_t, const void*, size_t) override { return true; }
    uint64_t insert_fence() override { return 1; }
    bool fence_done(uint64_t) override { return true; }
    std::unique_ptr<gfx::Program> create_program(gfx::Stage, const void*, size_t, const gfx::ProgramLayout*) override {
        return std::make_unique<DummyProg>();
    }
    void set_render_target(gfx::Texture*, gfx::Texture*) override {}
    void target_size(int& w, int& h) const override {
        w = 960;
        h = 544;
    }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void set_constants(gfx::Stage, int, const void*, size_t) override {}
    void set_texture(gfx::Stage, int, gfx::Texture* t) override {
        if (t) {
            if (live_textures.count(t) == 0) saw_dangling_texture_bind = true;
            else static_cast<DummyTex*>(t)->ever_used = true;
            bound_textures.push_back(t);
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
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture* src, gfx::Texture* dst) override {
        if (src) static_cast<DummyTex*>(src)->ever_used = true;
        if (dst) static_cast<DummyTex*>(dst)->ever_used = true;
    }

    bool texture_in_fast_memory(const gfx::Texture* t) const override {
        return !t || static_cast<const DummyTex*>(t)->in_fast;
    }
    bool texture_ever_used(const gfx::Texture* t) const override {
        return t && static_cast<const DummyTex*>(t)->ever_used;
    }
    size_t prewarm_texture_working_set(size_t additional_bytes) override {
        prewarm_calls++;
        prewarm_bytes += additional_bytes;
        return additional_bytes;
    }
    bool can_prewarm_textures(size_t next_bytes = 0, bool speculative_inactive = false) const override {
        if (!allow_prewarm) return false;
        if (speculative_inactive && !allow_inactive_prewarm) return false;
        return next_bytes <= max_single_prewarm_bytes;
    }
};

int64_t g_fake_c_heap_free = -1;
int64_t fake_c_heap_probe() { return g_fake_c_heap_free; }

Texture2D* make_tex(int w, int h, const char* name) {
    auto* t = new Texture2D();
    t->name = name;
    t->reinitialize(w, h, false, 0xffffffffu);
    return t;
}

Sprite* make_sprite(Texture2D* tex) {
    auto* sp = new Sprite();
    sp->texture = tex;
    sp->rect = {0, 0, float(tex ? tex->width : 8), float(tex ? tex->height : 8)};
    sp->pixels_per_unit = 16.0f;
    sp->build_fallback_quad();
    return sp;
}

GameObject* make_go(int32_t scene_handle, const char* name) {
    auto* go = new GameObject();
    go->name = name;
    go->scene_handle = scene_handle;
    auto* tr = new Transform();
    go->add_component(tr, false);
    return go;
}

}  // namespace

RADICAL_TEST_MAIN() {
    TrackingDevice dev;
    set_device_for_test(&dev);

    // Scene 1: SpriteRenderer + Material + PropertyBlock + Tilemap + ParticleSystem + CanvasRenderer + Animator + pack stand-in.
    GameObject* go_sr = make_go(1, "Hero");
    auto* sr = new SpriteRenderer();
    go_sr->add_component(sr, false);
    Texture2D* tex_sr = make_tex(32, 32, "sr_main");
    Texture2D* tex_sr_alpha = make_tex(32, 32, "sr_alpha");
    Sprite* sp_sr = make_sprite(tex_sr);
    sp_sr->alpha_texture = tex_sr_alpha;
    sr->sprite = sp_sr;

    Texture2D* tex_mat = make_tex(16, 16, "mat_tex");
    auto* mat = new Material();
    mat->props.set_texture(property_id("_MainTex"), tex_mat);
    sr->set_shared_material(0, mat);

    Texture2D* tex_pb = make_tex(16, 16, "pb_tex");
    sr->edit_property_block().set_texture(property_id("_BumpMap"), tex_pb);

    // Tilemap with static sprite and animated frame sprites.
    GameObject* go_tm = make_go(1, "Floor");
    auto* tm = new Tilemap();
    go_tm->add_component(tm, false);
    Texture2D* tex_tm_static = make_tex(64, 64, "tm_static");
    Texture2D* tex_tm_anim0 = make_tex(64, 64, "tm_anim0");
    Texture2D* tex_tm_anim1 = make_tex(64, 64, "tm_anim1");
    tm->sprites.push_back(make_sprite(tex_tm_static));
    Tilemap::Anim anim;
    anim.sprites.push_back(make_sprite(tex_tm_anim0));
    anim.sprites.push_back(make_sprite(tex_tm_anim1));
    tm->anims.push_back(std::move(anim));

    // ParticleSystem (texture sheet sprite) + ParticleSystemRenderer (material texture).
    GameObject* go_ps = make_go(1, "Sparks");
    auto* ps = new particles::ParticleSystem();
    auto* psr = new particles::ParticleSystemRenderer();
    go_ps->add_component(ps, false);
    go_ps->add_component(psr, false);
    Texture2D* tex_ps_sheet = make_tex(16, 16, "ps_sheet");
    Sprite* sp_ps_sheet = make_sprite(tex_ps_sheet);
    ps->edit().texture_sheet.ensure().enabled = true;
    ps->edit().texture_sheet.ensure().mode = 1;
    ps->edit().texture_sheet.ensure().sprite_ids.push_back(sp_ps_sheet->instance_id);
    Texture2D* tex_ps_mat = make_tex(16, 16, "ps_mat");
    auto* ps_mat = new Material();
    ps_mat->props.set_texture(property_id("_MainTex"), tex_ps_mat);
    psr->set_shared_material(0, ps_mat);

    // CanvasRenderer UI texture.
    GameObject* go_ui = make_go(1, "HudIcon");
    auto* cr = new CanvasRenderer();
    go_ui->add_component(cr, false);
    Texture2D* tex_ui = make_tex(32, 32, "ui_tex");
    cr->ensure_data().texture = tex_ui;

    // Animator -> AnimatorOverrideController -> base AnimatorController -> AnimationClip pptr sprite keyframe.
    GameObject* go_anim = make_go(1, "Enemy");
    auto* animator = new Animator();
    go_anim->add_component(animator, false);
    auto* base_ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
    auto* ov_ctrl = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
    ov_ctrl->base_controller = base_ctrl;
    auto* clip = new AnimationClip();
    Texture2D* tex_clip = make_tex(32, 32, "clip_keyframe");
    Sprite* sp_clip = make_sprite(tex_clip);
    auto clip_data = std::make_shared<anim::ClipData>();
    clip_data->pptrs.push_back({0, 1});
    clip_data->pptr_ids.push_back(sp_clip->instance_id);
    clip_data->pptr_resolved.push_back(1);
    clip->data = clip_data;
    base_ctrl->clips.push_back(clip);
    animator->controller = ov_ctrl;

    // Texture-pack stand-in (pack_source >= 0): MUST be skipped!
    GameObject* go_pack = make_go(1, "PackedAtlas");
    auto* sr_pack = new SpriteRenderer();
    go_pack->add_component(sr_pack, false);
    Texture2D* tex_pack = make_tex(128, 128, "pack_standin");
    tex_pack->pack_source = 7;
    sr_pack->sprite = make_sprite(tex_pack);

    // Inactive scene GameObject: static SpriteRenderer is skipped (e.g. disabled title backgrounds),
    // while an inactive Animator's clip keyframes ARE prewarmed (e.g. inactive boss/enemy waiting for trigger).
    GameObject* go_inact_bg = make_go(1, "InactiveBG");
    go_inact_bg->set_active_self(false);
    auto* sr_inact = new SpriteRenderer();
    go_inact_bg->add_component(sr_inact, false);
    Texture2D* tex_inact_bg = make_tex(64, 64, "inactive_bg");
    sr_inact->sprite = make_sprite(tex_inact_bg);

    GameObject* go_inact_boss = make_go(1, "InactiveBoss");
    go_inact_boss->set_active_self(false);
    auto* anim_inact = new Animator();
    go_inact_boss->add_component(anim_inact, false);
    auto* boss_ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
    auto* boss_clip = new AnimationClip();
    Texture2D* tex_inact_boss = make_tex(32, 32, "inactive_boss_clip");
    Sprite* sp_inact_boss = make_sprite(tex_inact_boss);
    auto boss_clip_data = std::make_shared<anim::ClipData>();
    boss_clip_data->pptrs.push_back({0, 2});
    boss_clip_data->pptr_ids.push_back(sp_inact_boss->instance_id);
    boss_clip_data->pptr_resolved.push_back(1);
    boss_clip->data = boss_clip_data;
    boss_ctrl->clips.push_back(boss_clip);
    anim_inact->controller = boss_ctrl;

    // Scene 2 and DontDestroyOnLoad (-1): MUST NOT be uploaded when prewarming scene 1!
    GameObject* go_s2 = make_go(2, "OtherScene");
    auto* sr_s2 = new SpriteRenderer();
    go_s2->add_component(sr_s2, false);
    Texture2D* tex_s2 = make_tex(32, 32, "scene2_tex");
    sr_s2->sprite = make_sprite(tex_s2);

    GameObject* go_ddol = make_go(-1, "Singleton");
    auto* sr_ddol = new SpriteRenderer();
    go_ddol->add_component(sr_ddol, false);
    Texture2D* tex_ddol = make_tex(32, 32, "ddol_tex");
    sr_ddol->sprite = make_sprite(tex_ddol);

    // 1. Prewarm scene 1.
    const ScenePrewarmStats s1 = prewarm_scene_textures(1);
    expect(dev.prewarm_calls == 1, "working set prewarmed once before uploads");
    expect(dev.prewarm_before_first_texture, "working set prewarm runs before first texture upload");
    expect(dev.prewarm_bytes > 0, "working set prewarm requested positive byte estimate");
    expect(s1.textures_uploaded == 12, "all 12 non-pack scene-1 textures uploaded");
    expect(s1.textures_skipped_pack == 1, "1 texture-pack stand-in skipped");
    expect(tex_inact_bg->tex == nullptr && tex_inact_bg->dirty, "inactive scene static SpriteRenderer NOT prewarmed");
    expect(tex_inact_boss->tex != nullptr, "inactive scene Animator clip keyframe IS prewarmed");
    expect(tex_sr->tex != nullptr && !tex_sr->dirty, "SpriteRenderer texture uploaded");
    expect(tex_sr_alpha->tex != nullptr, "Sprite alpha texture uploaded");
    expect(tex_mat->tex != nullptr, "Material texture uploaded");
    expect(tex_pb->tex != nullptr, "PropertyBlock texture uploaded");
    expect(tex_tm_static->tex != nullptr, "Tilemap static sprite texture uploaded");
    expect(tex_tm_anim0->tex != nullptr && tex_tm_anim1->tex != nullptr, "Tilemap anim frame textures uploaded");
    expect(tex_ps_sheet->tex != nullptr, "ParticleSystem texture-sheet sprite uploaded");
    expect(tex_ps_mat->tex != nullptr, "ParticleSystemRenderer material texture uploaded");
    expect(tex_ui->tex != nullptr, "CanvasRenderer texture uploaded");
    expect(tex_clip->tex != nullptr, "AnimationClip pptr keyframe sprite texture uploaded");
    expect(tex_pack->tex == nullptr && tex_pack->dirty, "pack_source >= 0 texture NOT materialized/uploaded");
    expect(tex_s2->tex == nullptr && tex_s2->dirty, "other scene texture NOT uploaded");
    expect(tex_ddol->tex == nullptr && tex_ddol->dirty, "unrelated DontDestroyOnLoad texture NOT uploaded");

    // 2. Second prewarm of scene 1 is a no-op for already-uploaded textures.
    const int created_before = dev.textures_created;
    const ScenePrewarmStats s1_again = prewarm_scene_textures(1);
    expect(s1_again.textures_uploaded == 0, "second prewarm uploads 0 new textures");
    expect(s1_again.textures_already_ready == 12, "second prewarm sees 12 textures ready");
    expect(dev.textures_created == created_before, "no redundant device texture creations");

    // 3. RADICAL_SCENE_PREWARM=0 disables prewarm cleanly.
    radical::test::set_env("RADICAL_SCENE_PREWARM", "0");
    const ScenePrewarmStats s2_off = prewarm_scene_textures(2);
    expect(s2_off.textures_uploaded == 0 && tex_s2->tex == nullptr, "RADICAL_SCENE_PREWARM=0 disables prewarm");

    radical::test::set_env("RADICAL_SCENE_PREWARM", "1");
    const ScenePrewarmStats s2_on = prewarm_scene_textures(2);
    expect(s2_on.textures_uploaded == 1 && tex_s2->tex != nullptr, "scene 2 prewarm uploads scene 2 texture");

    // 4. Device memory pressure (can_prewarm_textures() == false) stops prewarm cleanly.
    GameObject* go_s3 = make_go(3, "PressureScene");
    auto* sr_s3 = new SpriteRenderer();
    go_s3->add_component(sr_s3, false);
    Texture2D* tex_s3 = make_tex(32, 32, "scene3_tex");
    sr_s3->sprite = make_sprite(tex_s3);
    dev.allow_prewarm = false;
    const ScenePrewarmStats s3_low = prewarm_scene_textures(3);
    expect(s3_low.textures_uploaded == 0 && tex_s3->tex == nullptr, "low memory headroom stops prewarm cleanly");
    dev.allow_prewarm = true;

    // 5. Per-allocation CDRAM floor: skip oversized texture while still admitting smaller texture that fits.
    GameObject* go_s4_big = make_go(4, "CdramBig");
    auto* sr_s4_big = new SpriteRenderer();
    go_s4_big->add_component(sr_s4_big, false);
    Texture2D* tex_s4_big = make_tex(256, 256, "cdram_big");  // 256 KiB
    sr_s4_big->sprite = make_sprite(tex_s4_big);
    GameObject* go_s4_small = make_go(4, "CdramSmall");
    auto* sr_s4_small = new SpriteRenderer();
    go_s4_small->add_component(sr_s4_small, false);
    Texture2D* tex_s4_small = make_tex(16, 16, "cdram_small");  // 1 KiB
    sr_s4_small->sprite = make_sprite(tex_s4_small);
    dev.max_single_prewarm_bytes = 64 * 1024;
    const ScenePrewarmStats s4 = prewarm_scene_textures(4);
    expect(s4.textures_uploaded == 1 && tex_s4_big->tex == nullptr && tex_s4_small->tex != nullptr,
           "per-allocation CDRAM floor skips oversized texture without blocking smaller ones");
    dev.max_single_prewarm_bytes = SIZE_MAX;

    // 6. C-heap reserve check: skip decode exceeding free_heap - kScenePrewarmMinFreeCHeap,
    //    stop completely at <= kScenePrewarmMinFreeCHeap.
    set_prewarm_c_heap_probe_for_test(&fake_c_heap_probe);
    GameObject* go_s5_big = make_go(5, "CHeapBig");
    auto* sr_s5_big = new SpriteRenderer();
    go_s5_big->add_component(sr_s5_big, false);
    Texture2D* tex_s5_big = make_tex(512, 512, "cheap_big");  // 1 MiB RGBA -> 2 MiB conservative decode cost
    tex_s5_big->source_loaded = false;  // stand in for a serialized texture awaiting its first read
    sr_s5_big->sprite = make_sprite(tex_s5_big);
    GameObject* go_s5_small = make_go(5, "CHeapSmall");
    auto* sr_s5_small = new SpriteRenderer();
    go_s5_small->add_component(sr_s5_small, false);
    Texture2D* tex_s5_small = make_tex(16, 16, "cheap_small");  // 1 KiB RGBA -> 2 KiB conservative decode cost
    sr_s5_small->sprite = make_sprite(tex_s5_small);
    g_fake_c_heap_free = int64_t(kScenePrewarmMinFreeCHeap) + 64 * 1024;  // 64 KiB above reserve
    const ScenePrewarmStats s5 = prewarm_scene_textures(5);
    expect(s5.textures_uploaded == 1 && tex_s5_big->tex == nullptr && tex_s5_small->tex != nullptr,
           "C-heap check skips large decode while admitting small texture within reserve");
    g_fake_c_heap_free = int64_t(kScenePrewarmMinFreeCHeap) - 256 * 1024;  // below reserve
    const ScenePrewarmStats s5_low = prewarm_scene_textures(5);
    expect(s5_low.textures_uploaded == 0 && tex_s5_big->tex == nullptr,
           "C-heap below reserve stops optional prewarm uploads");
    expect(tex_s5_big->prewarm_deferred_for(5) && !tex_s5_big->prewarm_deferred_for(6),
           "deferred upload keeps read-ahead for its scene only");
    expect(!tex_s5_small->prewarm_deferred_for(5), "resident texture does not queue a second read");
    tex_s5_big->revoke_prewarm_eviction();
    expect(!tex_s5_big->prewarm_deferred_for(5), "a script write cancels deferred read-ahead");
    set_prewarm_c_heap_probe_for_test(nullptr);

    // 7. Clip PPtr safety: unresolved clip PPtrs never mutate ClipData::pptr_resolved, and non-Sprite/Texture2D
    //    resolved entries (e.g. MonoBehaviour) are not enqueued.
    GameObject* go_s6 = make_go(6, "ClipSafety");
    auto* anim_s6 = new Animator();
    go_s6->add_component(anim_s6, false);
    auto* ctrl_s6 = new RuntimeAnimatorController(ClassID::AnimatorController);
    auto* clip_s6 = new AnimationClip();
    auto clip_s6_data = std::make_shared<anim::ClipData>();
    auto* mb_s6 = new MonoBehaviour();
    clip_s6_data->pptrs.push_back({0, 100});
    clip_s6_data->pptr_ids.push_back(0);
    clip_s6_data->pptr_resolved.push_back(0);
    clip_s6_data->pptrs.push_back({0, 101});
    clip_s6_data->pptr_ids.push_back(mb_s6->instance_id);
    clip_s6_data->pptr_resolved.push_back(1);
    clip_s6->data = clip_s6_data;
    ctrl_s6->clips.push_back(clip_s6);
    anim_s6->controller = ctrl_s6;
    const ScenePrewarmStats s6 = prewarm_scene_textures(6);
    expect(clip_s6_data->pptr_resolved[0] == 0 && clip_s6_data->pptr_ids[0] == 0,
           "prewarm never mutates ClipData::pptr_resolved cache");
    expect(s6.textures_uploaded == 0, "non-Sprite/Texture2D clip PPtr (MonoBehaviour) is not enqueued");

    // 8. Every prewarm upload passes fast_memory_only=true and no_reclaim=true so optional work
    //    can never spill to slower memory or evict live GPU resources.
    expect(dev.all_prewarm_fast_only, "all scene prewarm uploads set fast_memory_only=true");
    expect(dev.all_prewarm_no_reclaim, "all scene prewarm uploads set no_reclaim=true");

    // 9. AnimatorOverrideController: overridden base clip is NOT uploaded when replaced by non-null override.
    GameObject* go_ov = make_go(7, "OverrideEnemy");
    auto* anim_ov = new Animator();
    go_ov->add_component(anim_ov, false);
    auto* base_c7 = new RuntimeAnimatorController(ClassID::AnimatorController);
    auto* ov_c7 = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
    ov_c7->base_controller = base_c7;
    auto make_clip_with_tex = [](const char* tname, int64_t pid, Texture2D*& out_tex) {
        auto* c = new AnimationClip();
        out_tex = make_tex(32, 32, tname);
        Sprite* sp = make_sprite(out_tex);
        auto cd = std::make_shared<anim::ClipData>();
        cd->pptrs.push_back({0, pid});
        cd->pptr_ids.push_back(sp->instance_id);
        cd->pptr_resolved.push_back(1);
        c->data = cd;
        return c;
    };
    Texture2D *tex_c7_orig = nullptr, *tex_c7_repl = nullptr, *tex_c7_kept = nullptr;
    AnimationClip* c7_orig = make_clip_with_tex("c7_orig", 201, tex_c7_orig);
    AnimationClip* c7_repl = make_clip_with_tex("c7_repl", 202, tex_c7_repl);
    AnimationClip* c7_kept = make_clip_with_tex("c7_kept", 203, tex_c7_kept);
    base_c7->clips.push_back(c7_orig);
    base_c7->clips.push_back(c7_kept);
    ov_c7->overrides.push_back({c7_orig, c7_repl});
    ov_c7->overrides.push_back({c7_kept, nullptr});  // null override keeps base clip
    anim_ov->controller = ov_c7;
    const ScenePrewarmStats s7 = prewarm_scene_textures(7);
    expect(s7.textures_uploaded == 2, "override controller uploads replacement + non-overridden base clip only");
    expect(tex_c7_orig->tex == nullptr && tex_c7_orig->dirty, "overridden base clip texture NOT uploaded");
    expect(tex_c7_repl->tex != nullptr, "override replacement clip texture uploaded");
    expect(tex_c7_kept->tex != nullptr, "non-overridden base clip texture uploaded");

    // 10. Active-first priority & stricter inactive floor: active textures upload when inactive floor denies.
    GameObject* go_s8_inact = make_go(8, "S8InactiveBoss");
    go_s8_inact->set_active_self(false);
    auto* anim_s8 = new Animator();
    go_s8_inact->add_component(anim_s8, false);
    auto* ctrl_s8 = new RuntimeAnimatorController(ClassID::AnimatorController);
    Texture2D* tex_s8_inact = nullptr;
    ctrl_s8->clips.push_back(make_clip_with_tex("s8_inact", 204, tex_s8_inact));
    anim_s8->controller = ctrl_s8;
    GameObject* go_s8_act = make_go(8, "S8ActiveHero");
    auto* sr_s8 = new SpriteRenderer();
    go_s8_act->add_component(sr_s8, false);
    Texture2D* tex_s8_act = make_tex(32, 32, "s8_act");
    sr_s8->sprite = make_sprite(tex_s8_act);
    dev.allow_inactive_prewarm = false;
    const ScenePrewarmStats s8 = prewarm_scene_textures(8);
    expect(s8.textures_uploaded == 1 && tex_s8_act->tex != nullptr && tex_s8_inact->tex == nullptr,
           "active texture uploads while inactive-only texture is skipped under stricter inactive floor");
    dev.allow_inactive_prewarm = true;

    // 11. Prewarm failure does NOT poison upload_failed_frame for a real draw on the same frame.
    GameObject* go_s9 = make_go(9, "S9FailPrewarm");
    auto* sr_s9 = new SpriteRenderer();
    go_s9->add_component(sr_s9, false);
    Texture2D* tex_s9 = make_tex(32, 32, "s9_tex");
    sr_s9->sprite = make_sprite(tex_s9);
    dev.fail_create = true;
    const ScenePrewarmStats s9 = prewarm_scene_textures(9);
    expect(s9.textures_uploaded == 0 && tex_s9->tex == nullptr && tex_s9->dirty,
           "failed prewarm leaves texture unloaded");
    dev.fail_create = false;
    expect(tex_s9->gpu() != nullptr && !tex_s9->dirty,
           "real gpu() on same frame succeeds immediately after failed optional prewarm");

    // 12. Pressure eviction: gfx::reclaim_memory() evicts never-drawn prewarmed textures
    //     (inactive-only first, largest first), preserves drawn & game-loaded textures, and
    //     evicted textures cleanly reload via gpu().
    // Mark all earlier prewarmed textures as drawn so only scene 10's candidates are eligible.
    for (Object* o : objects_of_class_raw(ClassID::Texture2D)) {
        auto* t = static_cast<Texture2D*>(o);
        if (t && t->tex) static_cast<DummyTex*>(t->tex.get())->ever_used = true;
    }
    GameObject* go_s10_act_big = make_go(10, "S10ActBig");
    auto* sr_s10_ab = new SpriteRenderer();
    go_s10_act_big->add_component(sr_s10_ab, false);
    Texture2D* tex_s10_act_big = make_tex(128, 128, "s10_act_big");  // 64 KiB
    sr_s10_ab->sprite = make_sprite(tex_s10_act_big);

    GameObject* go_s10_act_drawn = make_go(10, "S10ActDrawn");
    auto* sr_s10_ad = new SpriteRenderer();
    go_s10_act_drawn->add_component(sr_s10_ad, false);
    Texture2D* tex_s10_drawn = make_tex(128, 128, "s10_drawn");  // 64 KiB (marked drawn)
    sr_s10_ad->sprite = make_sprite(tex_s10_drawn);

    GameObject* go_s10_inact = make_go(10, "S10InactBoss");
    go_s10_inact->set_active_self(false);
    auto* anim_s10 = new Animator();
    go_s10_inact->add_component(anim_s10, false);
    auto* ctrl_s10 = new RuntimeAnimatorController(ClassID::AnimatorController);
    auto* c10_sm = new AnimationClip();
    Texture2D* tex_s10_inact_sm = make_tex(32, 32, "s10_inact_sm");  // 4 KiB
    Sprite* sp_s10_sm = make_sprite(tex_s10_inact_sm);
    auto cd10_sm = std::make_shared<anim::ClipData>();
    cd10_sm->pptrs.push_back({0, 301});
    cd10_sm->pptr_ids.push_back(sp_s10_sm->instance_id);
    cd10_sm->pptr_resolved.push_back(1);
    c10_sm->data = cd10_sm;
    auto* c10_lg = new AnimationClip();
    Texture2D* tex_s10_inact_lg = make_tex(64, 64, "s10_inact_lg");  // 16 KiB
    Sprite* sp_s10_lg = make_sprite(tex_s10_inact_lg);
    auto cd10_lg = std::make_shared<anim::ClipData>();
    cd10_lg->pptrs.push_back({0, 302});
    cd10_lg->pptr_ids.push_back(sp_s10_lg->instance_id);
    cd10_lg->pptr_resolved.push_back(1);
    c10_lg->data = cd10_lg;
    ctrl_s10->clips.push_back(c10_sm);
    ctrl_s10->clips.push_back(c10_lg);
    anim_s10->controller = ctrl_s10;

    // A non-prewarmed (game-loaded) unused texture must never be evicted by prewarm reclaim.
    Texture2D* tex_s10_game = make_tex(128, 128, "s10_game");
    expect(tex_s10_game->gpu() != nullptr, "game-loaded texture uploads");

    const ScenePrewarmStats s10 = prewarm_scene_textures(10);
    expect(s10.textures_uploaded == 4, "scene 10 prewarms all 4 textures");
    static_cast<DummyTex*>(tex_s10_drawn->tex.get())->ever_used = true;

    // Request 16 KiB: must evict ONLY the largest inactive-only never-drawn texture (tex_s10_inact_lg = 16 KiB).
    const size_t r1 = gfx::reclaim_memory(16 * 1024);
    expect(r1 == 16 * 1024, "reclaim frees exact 16 KiB from largest inactive-only prewarmed texture");
    expect(tex_s10_inact_lg->tex == nullptr && tex_s10_inact_lg->dirty,
           "largest inactive-only texture evicted first");
    expect(tex_s10_inact_sm->tex != nullptr, "smaller inactive texture still resident");
    expect(tex_s10_act_big->tex != nullptr, "active never-drawn texture preserved while inactive suffices");
    expect(tex_s10_drawn->tex != nullptr, "drawn prewarmed texture preserved");
    expect(tex_s10_game->tex != nullptr, "game-loaded texture preserved");

    // Request 100 KiB: evicts remaining inactive (4 KiB) + active never-drawn (64 KiB) = 68 KiB,
    // still preserving drawn prewarmed texture and game-loaded texture.
    const size_t r2 = gfx::reclaim_memory(100 * 1024);
    expect(r2 == 4 * 1024 + 64 * 1024, "second reclaim evicts remaining inactive + active never-drawn textures");
    expect(tex_s10_inact_sm->tex == nullptr && tex_s10_act_big->tex == nullptr,
           "remaining never-drawn prewarmed textures evicted");
    expect(tex_s10_drawn->tex != nullptr, "drawn prewarmed texture NEVER evicted");
    expect(tex_s10_game->tex != nullptr, "game-loaded texture NEVER evicted");

    // Reloading an evicted texture via gpu() succeeds cleanly.
    expect(tex_s10_inact_lg->gpu() != nullptr && !tex_s10_inact_lg->dirty,
           "evicted prewarmed texture cleanly reloads on first real gpu() use");

    // 13. Pending draw batch protection: if uploading a later mesh's texture triggers reclaim
    //     before flush_batch() submits the pending batch, the pending batch's prewarmed texture
    //     must NOT be evicted (preventing a use-after-free), while unrelated unused prewarmed
    //     textures still get evicted.
    {
        for (Object* o : objects_of_class_raw(ClassID::Texture2D)) {
            auto* t = static_cast<Texture2D*>(o);
            if (t && t->tex) static_cast<DummyTex*>(t->tex.get())->ever_used = true;
        }
        GameObject* go_s11_a = make_go(11, "BatchA");
        auto* sr_s11_a = new SpriteRenderer();
        go_s11_a->add_component(sr_s11_a, false);
        Texture2D* tex_batch_a = make_tex(64, 64, "s11_batch_a");
        sr_s11_a->sprite = make_sprite(tex_batch_a);

        GameObject* go_s11_u = make_go(11, "Unrelated");
        auto* sr_s11_u = new SpriteRenderer();
        go_s11_u->add_component(sr_s11_u, false);
        Texture2D* tex_unrelated = make_tex(64, 64, "s11_unrelated");
        sr_s11_u->sprite = make_sprite(tex_unrelated);

        const ScenePrewarmStats s11 = prewarm_scene_textures(11);
        expect(s11.textures_uploaded == 2 && tex_batch_a->tex && tex_unrelated->tex,
               "scene 11 prewarms batch texture A and unrelated texture");
        const gfx::Texture* ptr_a = tex_batch_a->tex.get();

        // Build a minimal 1-pass batchable shader binding _MainTex.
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

        auto* mat_a = new Material();
        mat_a->shader = sh;
        mat_a->props.set_texture(property_id("_MainTex"), tex_batch_a);

        Texture2D* tex_batch_b = make_tex(64, 64, "s11_batch_b");  // NOT prewarmed: uploads during prepare_pass
        auto* mat_b = new Material();
        mat_b->shader = sh;
        mat_b->props.set_texture(property_id("_MainTex"), tex_batch_b);

        auto* mesh = new Mesh();
        const float verts[9] = {0, 0, 0, 1, 0, 0, 0, 1, 0};
        const uint32_t idxs[3] = {0, 1, 2};
        mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(verts), 3, false);
        mesh->set_indices(0, 0, idxs, 3, false, 0);

        GameObject* cam_go = make_go(11, "Cam");
        auto* cam = new Camera();
        cam_go->add_component(cam, false);
        cam->orthographic = true;

        // Queue two items with mat_a (different matrices -> multi-item batch submitting b.prepared)
        // followed by mat_b whose tex_batch_b upload triggers reclaim_memory(0) before flush_batch!
        Matrix4 m0 = Matrix4::identity();
        Matrix4 m1 = Matrix4::identity();
        m1.m[12] = 1.0f;
        Matrix4 m2 = Matrix4::identity();
        m2.m[12] = 2.0f;
        queue_mesh(mesh, 0, m0, mat_a, 0, cam, nullptr);
        queue_mesh(mesh, 0, m1, mat_a, 0, cam, nullptr);
        queue_mesh(mesh, 0, m2, mat_b, 0, cam, nullptr);

        dev.reclaim_on_game_create = true;
        dev.game_create_reclaims = 0;
        dev.draw_calls = 0;
        dev.saw_dangling_texture_bind = false;
        dev.bound_textures.clear();

        CameraHooks no_hooks;
        render_frame({cam}, no_hooks, "pending-batch-reclaim");
        dev.reclaim_on_game_create = false;

        expect(dev.game_create_reclaims > 0, "uploading later batch item triggered reclaim before flush");
        expect(!dev.saw_dangling_texture_bind, "pending batch prewarmed texture was never bound as dangling");
        expect(tex_batch_a->tex.get() == ptr_a, "pending batch texture A was protected from eviction");
        expect(tex_unrelated->tex == nullptr && tex_unrelated->dirty,
               "unrelated unused prewarmed texture was still evicted under pressure");
        expect(dev.draw_calls >= 2, "both pending batch and following mesh submitted draws cleanly");
    }

    // 14. Script content mutations revoke prewarm eviction eligibility so generated pixels are
    //     never discarded and replaced by stale serialized asset data.
    {
        for (Object* o : objects_of_class_raw(ClassID::Texture2D)) {
            auto* t = static_cast<Texture2D*>(o);
            if (t && t->tex) static_cast<DummyTex*>(t->tex.get())->ever_used = true;
        }
        auto fake_serialized_ref = []() {
            serialize::ObjectRef ref;
            ref.file = reinterpret_cast<serialize::SerializedFile*>(uintptr_t(0x1000));
            ref.path_id = 777;
            return ref;
        };

        // Case A: SetPixels + Apply(false, true) on a prewarmed serialized texture before first draw.
        GameObject* go_s12 = make_go(12, "ScriptMutated");
        auto* sr_s12 = new SpriteRenderer();
        go_s12->add_component(sr_s12, false);
        Texture2D* tex_apply = make_tex(32, 32, "s12_apply");
        tex_apply->source = fake_serialized_ref();
        tex_apply->source_loaded = true;
        sr_s12->sprite = make_sprite(tex_apply);

        // Case B: Reinitialize + Apply(false, true) on a prewarmed texture.
        GameObject* go_s12_reinit = make_go(12, "Reinit");
        auto* sr_s12_reinit = new SpriteRenderer();
        go_s12_reinit->add_component(sr_s12_reinit, false);
        Texture2D* tex_reinit = make_tex(32, 32, "s12_reinit");
        tex_reinit->source = fake_serialized_ref();
        tex_reinit->source_loaded = true;
        sr_s12_reinit->sprite = make_sprite(tex_reinit);

        // Case C: set_loaded_image + Apply(true, true) on a prewarmed texture.
        GameObject* go_s12_img = make_go(12, "LoadImg");
        auto* sr_s12_img = new SpriteRenderer();
        go_s12_img->add_component(sr_s12_img, false);
        Texture2D* tex_img = make_tex(32, 32, "s12_img");
        tex_img->source = fake_serialized_ref();
        tex_img->source_loaded = true;
        sr_s12_img->sprite = make_sprite(tex_img);

        // Case D: GPU copy into a prewarmed texture marks it ever_used and blocks eviction.
        GameObject* go_s12_copy = make_go(12, "GpuCopyDst");
        auto* sr_s12_copy = new SpriteRenderer();
        go_s12_copy->add_component(sr_s12_copy, false);
        Texture2D* tex_copy_dst = make_tex(32, 32, "s12_copy_dst");
        tex_copy_dst->source = fake_serialized_ref();
        tex_copy_dst->source_loaded = true;
        sr_s12_copy->sprite = make_sprite(tex_copy_dst);

        const ScenePrewarmStats s12 = prewarm_scene_textures(12);
        expect(s12.textures_uploaded == 4, "scene 12 prewarms all 4 textures");

        // Mutate A via cpu_rgba8 (SetPixels path) + Apply(false, make_non_readable=true).
        tex_apply->cpu_rgba8();
        tex_apply->pixels[0] = 0xAB;
        tex_apply->apply(false, true);
        expect(tex_apply->tex != nullptr && !tex_apply->readable && tex_apply->pixels.empty() && !tex_apply->source,
               "SetPixels + Apply(false, true) detaches source and revokes eviction eligibility");

        // Mutate B via reinitialize + apply(false, true).
        tex_reinit->reinitialize(16, 16, false, 0x11223344u);
        tex_reinit->apply(false, true);
        expect(tex_reinit->tex != nullptr && !tex_reinit->source, "reinitialize + apply detaches source");

        // Mutate C via set_loaded_image + apply(true, true).
        tex_img->set_loaded_image(8, 8, std::vector<uint8_t>(8 * 8 * 4, 0x55));
        tex_img->apply(true, true);
        expect(tex_img->tex != nullptr && !tex_img->source, "set_loaded_image + apply detaches source");

        // Mutate D via GPU copy into tex_copy_dst.
        dev.copy_texture(tex_apply->tex.get(), tex_copy_dst->tex.get());

        // Reclaim all eligible unused prewarmed textures: NONE of A/B/C/D may be evicted!
        const size_t r_mut = gfx::reclaim_memory(0);
        expect(r_mut == 0, "reclaim evicts 0 script-mutated / GPU-copied prewarmed textures");
        expect(tex_apply->tex != nullptr, "SetPixels + Apply(false, true) texture preserved across reclaim");
        expect(tex_reinit->tex != nullptr, "reinitialize + Apply texture preserved across reclaim");
        expect(tex_img->tex != nullptr, "set_loaded_image + Apply texture preserved across reclaim");
        expect(tex_copy_dst->tex != nullptr, "GPU copy destination texture preserved across reclaim");
    }

    // 13. Persistent DontDestroyOnLoad (-1) Animators:
    //     - Non-UI (Transform) active and inactive DDOL Animators ARE prewarmed (without walking DDOL SpriteRenderers).
    //     - UI (RectTransform) DDOL Animators are NOT prewarmed (avoids closed-menu/portrait CDRAM bloat).
    {
        auto make_anim_clip_tex = [](const char* name, int64_t path_id) {
            auto* ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
            auto* clip = new AnimationClip();
            Texture2D* tex = make_tex(32, 32, name);
            Sprite* sp = make_sprite(tex);
            auto data = std::make_shared<anim::ClipData>();
            data->pptrs.push_back({0, path_id});
            data->pptr_ids.push_back(sp->instance_id);
            data->pptr_resolved.push_back(1);
            clip->data = data;
            ctrl->clips.push_back(clip);
            return std::pair<RuntimeAnimatorController*, Texture2D*>{ctrl, tex};
        };

        GameObject* go_ddol_world_act = make_go(-1, "DdolPlayerActive");
        auto* anim_ddol_act = new Animator();
        go_ddol_world_act->add_component(anim_ddol_act, false);
        auto [ctrl_ddol_act, tex_ddol_act] = make_anim_clip_tex("ddol_world_active_clip", 201);
        anim_ddol_act->controller = ctrl_ddol_act;
        auto* sr_ddol_act = new SpriteRenderer();
        go_ddol_world_act->add_component(sr_ddol_act, false);
        Texture2D* tex_ddol_act_sr = make_tex(32, 32, "ddol_world_active_sr");
        sr_ddol_act->sprite = make_sprite(tex_ddol_act_sr);

        GameObject* go_ddol_world_inact = make_go(-1, "DdolPlayerInactive");
        go_ddol_world_inact->set_active_self(false);
        auto* anim_ddol_inact = new Animator();
        go_ddol_world_inact->add_component(anim_ddol_inact, false);
        auto [ctrl_ddol_inact, tex_ddol_inact] = make_anim_clip_tex("ddol_world_inactive_clip", 202);
        anim_ddol_inact->controller = ctrl_ddol_inact;

        auto* go_ddol_ui = new GameObject();
        go_ddol_ui->name = "DdolUiMenu";
        go_ddol_ui->scene_handle = -1;
        go_ddol_ui->add_component(new RectTransform(), false);
        auto* anim_ddol_ui = new Animator();
        go_ddol_ui->add_component(anim_ddol_ui, false);
        auto [ctrl_ddol_ui, tex_ddol_ui] = make_anim_clip_tex("ddol_ui_menu_clip", 203);
        anim_ddol_ui->controller = ctrl_ddol_ui;

        GameObject* go_s13 = make_go(13, "GameplayScene");
        (void)go_s13;
        const ScenePrewarmStats s13 = prewarm_scene_textures(13);
        expect(s13.textures_uploaded == 2, "only non-UI DDOL Animator clip textures uploaded");
        expect(tex_ddol_act->tex != nullptr, "active non-UI DDOL Animator clip keyframe IS prewarmed");
        expect(tex_ddol_inact->tex != nullptr, "inactive non-UI DDOL Animator clip keyframe IS prewarmed");
        expect(tex_ddol_act_sr->tex == nullptr && tex_ddol_act_sr->dirty,
               "DDOL GameObject SpriteRenderer is NOT walked when prewarming DDOL Animator");
        expect(tex_ddol_ui->tex == nullptr && tex_ddol_ui->dirty, "RectTransform UI DDOL Animator is NOT prewarmed");

        const ScenePrewarmStats s13_again = prewarm_scene_textures(13);
        expect(s13_again.textures_uploaded == 0 && s13_again.textures_already_ready == 2,
               "subsequent scene prewarm sees DDOL Animator textures already ready");
    }

    // 14. PlayableDirector scene_bindings to inactive scene GameObjects:
    //     - Prewarms textures on the bound inactive GameObject and its children (e.g. Timeline-activated UI).
    //     - Marks those textures speculative (from_inactive) so they yield when allow_inactive_prewarm is false.
    //     - Never leaks into a different scene_handle.
    {
        GameObject* go_dir = make_go(14, "CutSceneDirector");
        auto* pd = new PlayableDirector();
        go_dir->add_component(pd, false);

        GameObject* go_bound = make_go(14, "BoundInactiveDialogue");
        go_bound->set_active_self(false);
        auto* cr_bound = new CanvasRenderer();
        go_bound->add_component(cr_bound, false);
        Texture2D* tex_bound_bg = make_tex(32, 32, "bound_dialogue_bg");
        cr_bound->ensure_data().texture = tex_bound_bg;

        GameObject* go_bound_child = make_go(14, "BoundPortraitChild");
        go_bound_child->transform()->set_parent(go_bound->transform(), false);
        auto* sr_child = new SpriteRenderer();
        go_bound_child->add_component(sr_child, false);
        Texture2D* tex_bound_child = make_tex(32, 32, "bound_dialogue_portrait");
        sr_child->sprite = make_sprite(tex_bound_child);

        GameObject* go_unbound = make_go(14, "UnboundInactiveMenu");
        go_unbound->set_active_self(false);
        auto* cr_unbound = new CanvasRenderer();
        go_unbound->add_component(cr_unbound, false);
        Texture2D* tex_unbound = make_tex(32, 32, "unbound_inactive_menu");
        cr_unbound->ensure_data().texture = tex_unbound;

        GameObject* go_other_scene = make_go(99, "OtherSceneInactive");
        go_other_scene->set_active_self(false);
        auto* sr_other = new SpriteRenderer();
        go_other_scene->add_component(sr_other, false);
        Texture2D* tex_other = make_tex(32, 32, "other_scene_bound");
        sr_other->sprite = make_sprite(tex_other);

        pd->scene_bindings.push_back({1, go_bound->instance_id});
        pd->scene_bindings.push_back({2, go_other_scene->instance_id});

        // When speculative inactive prewarm is disabled, director-bound inactive textures are skipped.
        dev.allow_inactive_prewarm = false;
        const ScenePrewarmStats s14_no_inact = prewarm_scene_textures(14);
        expect(s14_no_inact.textures_uploaded == 0,
               "director-bound inactive textures respect allow_inactive_prewarm=false");
        expect(tex_bound_bg->tex == nullptr && tex_bound_child->tex == nullptr,
               "director-bound inactive textures stay unuploaded when inactive prewarm disallowed");
        dev.allow_inactive_prewarm = true;

        const ScenePrewarmStats s14 = prewarm_scene_textures(14);
        expect(s14.textures_uploaded == 2, "director-bound inactive parent + child textures uploaded");
        expect(tex_bound_bg->tex != nullptr, "director-bound inactive GameObject CanvasRenderer texture prewarmed");
        expect(tex_bound_child->tex != nullptr, "director-bound inactive child SpriteRenderer texture prewarmed");
        expect(tex_unbound->tex == nullptr && tex_unbound->dirty,
               "unbound inactive scene GameObject texture is NOT prewarmed");
        expect(tex_other->tex == nullptr && tex_other->dirty,
               "director binding to a different scene_handle is NOT prewarmed");
    }

    // 15. PlayableDirector scene_bindings to a Component (e.g. AnimationTrack -> Animator) on an
    //     inactive parent GameObject normalizes to the owning GameObject so sibling renderers and
    //     textured children are prewarmed even though the Animator was already visited by the
    //     inactive-component pass.
    {
        GameObject* go_dir = make_go(15, "AnimTrackDirector");
        auto* pd = new PlayableDirector();
        go_dir->add_component(pd, false);

        GameObject* go_actor = make_go(15, "BoundInactiveActor");
        go_actor->set_active_self(false);
        auto* anim_actor = new Animator();
        go_actor->add_component(anim_actor, false);
        auto* ctrl_actor = new RuntimeAnimatorController(ClassID::AnimatorController);
        auto* clip_actor = new AnimationClip();
        Texture2D* tex_anim_clip = make_tex(32, 32, "bound_actor_anim_clip");
        Sprite* sp_anim_clip = make_sprite(tex_anim_clip);
        auto clip_data = std::make_shared<anim::ClipData>();
        clip_data->pptrs.push_back({0, 301});
        clip_data->pptr_ids.push_back(sp_anim_clip->instance_id);
        clip_data->pptr_resolved.push_back(1);
        clip_actor->data = clip_data;
        ctrl_actor->clips.push_back(clip_actor);
        anim_actor->controller = ctrl_actor;

        auto* sr_actor = new SpriteRenderer();
        go_actor->add_component(sr_actor, false);
        Texture2D* tex_actor_default = make_tex(32, 32, "bound_actor_default_sprite");
        sr_actor->sprite = make_sprite(tex_actor_default);

        GameObject* go_child_ui = make_go(15, "BoundActorChildUI");
        go_child_ui->transform()->set_parent(go_actor->transform(), false);
        auto* cr_child_ui = new CanvasRenderer();
        go_child_ui->add_component(cr_child_ui, false);
        Texture2D* tex_child_ui = make_tex(32, 32, "bound_actor_child_ui");
        cr_child_ui->ensure_data().texture = tex_child_ui;

        GameObject* go_child_sp = make_go(15, "BoundActorChildSprite");
        go_child_sp->transform()->set_parent(go_actor->transform(), false);
        auto* sr_child_sp = new SpriteRenderer();
        go_child_sp->add_component(sr_child_sp, false);
        Texture2D* tex_child_sp = make_tex(32, 32, "bound_actor_child_sprite");
        sr_child_sp->sprite = make_sprite(tex_child_sp);

        // Unbound inactive actor with Animator + sibling SpriteRenderer must NOT walk sibling renderer.
        GameObject* go_unbound_actor = make_go(15, "UnboundInactiveActor");
        go_unbound_actor->set_active_self(false);
        go_unbound_actor->add_component(new Animator(), false);
        auto* sr_unbound = new SpriteRenderer();
        go_unbound_actor->add_component(sr_unbound, false);
        Texture2D* tex_unbound_sr = make_tex(32, 32, "unbound_actor_sibling_sr");
        sr_unbound->sprite = make_sprite(tex_unbound_sr);

        // Bound Animator on an inactive actor in a different scene must NOT be prewarmed.
        GameObject* go_other = make_go(99, "OtherSceneActor");
        go_other->set_active_self(false);
        auto* anim_other = new Animator();
        go_other->add_component(anim_other, false);
        auto* sr_other = new SpriteRenderer();
        go_other->add_component(sr_other, false);
        Texture2D* tex_other_sr = make_tex(32, 32, "other_scene_actor_sr");
        sr_other->sprite = make_sprite(tex_other_sr);

        pd->scene_bindings.push_back({1, anim_actor->instance_id});
        pd->scene_bindings.push_back({2, anim_other->instance_id});

        dev.allow_inactive_prewarm = false;
        const ScenePrewarmStats s15_no_inact = prewarm_scene_textures(15);
        expect(s15_no_inact.textures_uploaded == 0,
               "director-bound Animator owner subtree respects allow_inactive_prewarm=false");
        expect(tex_anim_clip->tex == nullptr && tex_actor_default->tex == nullptr &&
                   tex_child_ui->tex == nullptr && tex_child_sp->tex == nullptr,
               "bound Animator actor textures stay unuploaded when inactive prewarm disallowed");
        dev.allow_inactive_prewarm = true;

        const ScenePrewarmStats s15 = prewarm_scene_textures(15);
        expect(s15.textures_uploaded == 4,
               "director-bound Animator prewarms clip, sibling default sprite, and textured children");
        expect(tex_anim_clip->tex != nullptr, "bound Animator clip texture prewarmed");
        expect(tex_actor_default->tex != nullptr, "bound Animator sibling SpriteRenderer texture prewarmed");
        expect(tex_child_ui->tex != nullptr, "bound Animator child CanvasRenderer texture prewarmed");
        expect(tex_child_sp->tex != nullptr, "bound Animator child SpriteRenderer texture prewarmed");
        expect(tex_unbound_sr->tex == nullptr && tex_unbound_sr->dirty,
               "unbound inactive actor sibling SpriteRenderer is NOT prewarmed");
        expect(tex_other_sr->tex == nullptr && tex_other_sr->dirty,
               "director-bound Animator in another scene is NOT prewarmed");
    }

    // 16. Pack-backed prewarm sorts uploads by ascending (container, offset) within each scope,
    //     while keeping active textures ahead of inactive-only speculative textures.
    {
        namespace fs = std::filesystem;
        radical::test::TempDir tmp("radical-prewarm-sort-test-");
        const fs::path data_dir = tmp.path() / "Game_Data";
        const fs::path pack_dir = data_dir / "radical-textures";
        fs::create_directories(pack_dir);

        // Minimal valid v17 SerializedFile named "sharedassets0.assets" (for tex->source.file->name()).
        std::vector<uint8_t> meta;
        auto push_u32_le = [&](uint32_t v) {
            for (int i = 0; i < 4; i++) meta.push_back(uint8_t(v >> (8 * i)));
        };
        const char ver[] = "6000.0.60f1";
        meta.insert(meta.end(), ver, ver + sizeof ver);
        push_u32_le(5);
        meta.push_back(0);
        push_u32_le(0);  // types
        push_u32_le(0);  // objects
        push_u32_le(0);  // scripts
        push_u32_le(0);  // externals
        meta.push_back(0);
        const uint32_t data_off = uint32_t(meta.size()) + 20;
        std::vector<uint8_t> sf_bytes;
        for (uint32_t n : {uint32_t(meta.size()), data_off + 4, 17u, data_off})
            for (int i = 3; i >= 0; i--) sf_bytes.push_back(uint8_t(n >> (8 * i)));
        sf_bytes.resize(20, 0);
        sf_bytes.insert(sf_bytes.end(), meta.begin(), meta.end());
        sf_bytes.resize(data_off + 4, 0);
        auto sf = serialize::SerializedFile::open(std::make_unique<serialize::MemoryFile>(std::move(sf_bytes)),
                                                  "sharedassets0.assets", nullptr);
        expect(sf != nullptr, "synthetic SerializedFile opened for sorted prewarm test");

        // Build a 2-container texture substitution pack with 4 entries whose offsets are out of scene order:
        //   path_id 10: container 0, offset 32 (4x4 = 64B), active GO #1 (visited 1st)
        //   path_id 20: container 0, offset  0 (2x2 = 16B), active GO #2 (visited 2nd)
        //   path_id 30: container 1, offset  0 (8x8 = 256B), active GO #3 (visited 3rd)
        //   path_id 40: container 0, offset 16 (2x2 = 16B), inactive Animator (visited 4th, smallest c0 mid-offset)
        // Expected upload order: path_id 20 (w=2, c0:0) -> path_id 10 (w=4, c0:32) -> path_id 30 (w=8, c1:0)
        //                        -> path_id 40 (w=2, inactive c0:16).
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
        std::vector<uint8_t> c0(16 + 16 + 64, 0x33);
        std::vector<uint8_t> c1(256, 0x55);
        uint8_t own_sha[32];
        const uint8_t own_raw[4] = {1, 2, 3, 4};
        sha256(own_raw, sizeof own_raw, own_sha);
        struct Entry {
            int64_t id;
            const char* name;
            uint16_t w, h;
            uint32_t cont;
            uint64_t off, sz;
        };
        const Entry entries[] = {
            {10, "act_c0_off32", 4, 4, 0, 32, 64},
            {20, "act_c0_off0", 2, 2, 0, 0, 16},
            {30, "act_c1_off0", 8, 8, 1, 0, 256},
            {40, "inact_c0_off16", 2, 2, 0, 16, 16},
        };
        W w;
        w.raw(reinterpret_cast<const uint8_t*>("RTXS"), 4);
        w.le(1, 4);
        w.le(0, 4);
        w.str("sort-test");
        w.le(2, 4);  // containers
        w.le(2, 4);  // names
        w.le(4, 4);  // textures
        w.str("c0.bin");
        w.le(c0.size(), 8);
        w.str("c1.bin");
        w.le(c1.size(), 8);
        w.str("sharedassets0.assets");
        w.str("sharedassets0.assets.resS");
        for (const Entry& e : entries) {
            w.le(0, 4);
            w.le(uint64_t(e.id), 8);
            w.str(e.name);
            w.le(e.w, 4);
            w.le(e.h, 4);
            w.le(4, 4);
            w.le(1, 4);
            w.le(uint32_t(e.sz), 4);
            w.le(texture_subst::kStream, 1);
            w.le(0, 1);
            w.le(0, 2);
            w.le(1, 4);
            w.le(uint64_t(e.id) * 100, 8);
            w.le(sizeof own_raw, 8);
            w.raw(own_sha, 32);
            w.le(texture_subst::kRGBA8, 1);
            w.le(texture_subst::kCodecNone, 1);
            w.le(1, 1);
            w.le(0, 1);
            w.le(e.w, 2);
            w.le(e.h, 2);
            w.le(e.cont, 4);
            w.le(e.off, 8);
            w.le(e.sz, 8);
            uint8_t d[32];
            const std::vector<uint8_t>& cb = e.cont == 0 ? c0 : c1;
            sha256(cb.data() + e.off, size_t(e.sz), d);
            w.raw(d, 32);
        }
        std::ofstream(pack_dir / "c0.bin", std::ios::binary)
            .write(reinterpret_cast<const char*>(c0.data()), std::streamsize(c0.size()));
        std::ofstream(pack_dir / "c1.bin", std::ios::binary)
            .write(reinterpret_cast<const char*>(c1.data()), std::streamsize(c1.size()));
        std::ofstream(pack_dir / "manifest.bin", std::ios::binary)
            .write(reinterpret_cast<const char*>(w.b.data()), std::streamsize(w.b.size()));
        expect(texture_subst::open_for_data(data_dir.generic_string(), ""), "sort-test pack opens");

        // Create textures with source pointing into sf (readable=true so load_source falls through
        // cleanly to the pre-filled pixels without needing AssetDatabase open, while scene_prewarm
        // queries texture_subst::stored_location to order the uploads!).
        auto make_pack_tex = [&](int w_px, int h_px, const char* name, int64_t pid) {
            Texture2D* t = make_tex(w_px, h_px, name);
            t->readable = true;
            t->source = serialize::ObjectRef{sf.get(), pid};
            t->source_loaded = false;
            return t;
        };

        // Visit order in scene 16: pid 30 (c1:0, w=8) -> pid 10 (c0:32, w=4) -> pid 20 (c0:0, w=2) -> inactive pid 40 (c0:16, w=2)
        GameObject* go_p30 = make_go(16, "P30");
        auto* sr_p30 = new SpriteRenderer();
        go_p30->add_component(sr_p30, false);
        sr_p30->sprite = make_sprite(make_pack_tex(8, 8, "p30", 30));

        GameObject* go_p10 = make_go(16, "P10");
        auto* sr_p10 = new SpriteRenderer();
        go_p10->add_component(sr_p10, false);
        sr_p10->sprite = make_sprite(make_pack_tex(4, 4, "p10", 10));

        GameObject* go_p20 = make_go(16, "P20");
        auto* sr_p20 = new SpriteRenderer();
        go_p20->add_component(sr_p20, false);
        sr_p20->sprite = make_sprite(make_pack_tex(2, 2, "p20", 20));

        GameObject* go_p40 = make_go(16, "P40Inactive");
        go_p40->set_active_self(false);
        auto* anim_p40 = new Animator();
        go_p40->add_component(anim_p40, false);
        auto* ctrl_p40 = new RuntimeAnimatorController(ClassID::AnimatorController);
        auto* clip_p40 = new AnimationClip();
        Texture2D* tex_p40 = make_pack_tex(6, 6, "p40", 40);
        Sprite* sp_p40 = make_sprite(tex_p40);
        auto cd_p40 = std::make_shared<anim::ClipData>();
        cd_p40->pptrs.push_back({0, 40});
        cd_p40->pptr_ids.push_back(sp_p40->instance_id);
        cd_p40->pptr_resolved.push_back(1);
        clip_p40->data = cd_p40;
        ctrl_p40->clips.push_back(clip_p40);
        anim_p40->controller = ctrl_p40;

        dev.created_descs.clear();
        const ScenePrewarmStats s16 = prewarm_scene_textures(16);
        expect(s16.textures_uploaded == 4 && dev.created_descs.size() == 4,
               "scene 16 uploads all 4 pack-backed textures");
        if (dev.created_descs.size() == 4) {
            expect(dev.created_descs[0].width == 2 && dev.created_descs[1].width == 4 &&
                       dev.created_descs[2].width == 8 && dev.created_descs[3].width == 6,
                   "pack-backed uploads are sorted by (active, container, offset): c0:0 -> c0:32 -> c1:0 -> inactive c0:16");
        }
        texture_subst::close();
    }

    // 17. Scene-scoped baked lightmaps are prewarmed during prewarm_scene_textures(scene_handle)
    //     while lightmaps belonging to other scenes are untouched.
    {
        reset_lightmaps();
        Texture2D* lm17_color = make_tex(64, 64, "Lightmap-0_comp_light");
        Texture2D* lm17_dir = make_tex(64, 64, "Lightmap-0_comp_dir");
        Texture2D* lm17_mask = make_tex(64, 64, "Lightmap-0_comp_shadowmask");
        Texture2D* lm18_color = make_tex(64, 64, "Lightmap-other_comp_light");
        LightmapSettings s17_lm;
        LightmapData d17{};
        d17.color_id = lm17_color->instance_id;
        d17.direction_id = lm17_dir->instance_id;
        d17.shadow_mask_id = lm17_mask->instance_id;
        s17_lm.maps.push_back(d17);
        add_scene_lightmaps(17, s17_lm, {});
        LightmapSettings s18_lm;
        LightmapData d18{};
        d18.color_id = lm18_color->instance_id;
        s18_lm.maps.push_back(d18);
        add_scene_lightmaps(18, s18_lm, {});

        const ScenePrewarmStats s17 = prewarm_scene_textures(17);
        expect(s17.textures_uploaded == 3, "scene 17 prewarms all 3 baked lightmap textures");
        expect(lm17_color->tex != nullptr && lm17_dir->tex != nullptr && lm17_mask->tex != nullptr,
               "scene 17 lightmap color/direction/shadowmask uploaded");
        expect(lm18_color->tex == nullptr, "other scene's baked lightmap is not uploaded");
        reset_lightmaps();
    }

    // 18. RADICAL_PREWARM_ACTIVE_ONLY=1:
    //     - skips inactive scene Animator/ParticleSystem/Tilemap/PlayableDirector subtrees
    //     - still prewarms active scene objects
    //     - permits explicitly rooted active non-UI DontDestroyOnLoad Animators (without walking
    //       sibling SpriteRenderers) while skipping inactive DDOL Animators
    //     - preserves speculative_roots=true first-use Texture2D preloads independent of active-only filtering.
    {
        GameObject* go_act = make_go(19, "S19Active");
        auto* sr_act = new SpriteRenderer();
        go_act->add_component(sr_act, false);
        Texture2D* tex_act = make_tex(16, 16, "s19_act");
        sr_act->sprite = make_sprite(tex_act);

        auto make_clip_ctrl = [](Texture2D* tex, int64_t pid) {
            auto* ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
            auto* clip = new AnimationClip();
            Sprite* sp = make_sprite(tex);
            auto cd = std::make_shared<anim::ClipData>();
            cd->pptrs.push_back({0, pid});
            cd->pptr_ids.push_back(sp->instance_id);
            cd->pptr_resolved.push_back(1);
            clip->data = cd;
            ctrl->clips.push_back(clip);
            return ctrl;
        };

        GameObject* go_inact_boss = make_go(19, "S19InactiveBoss");
        go_inact_boss->set_active_self(false);
        auto* anim_inact = new Animator();
        go_inact_boss->add_component(anim_inact, false);
        Texture2D* tex_inact = make_tex(16, 16, "s19_inact_boss");
        anim_inact->controller = make_clip_ctrl(tex_inact, 1);

        // Active non-UI DontDestroyOnLoad Animator (with sibling SpriteRenderer that must NOT be walked).
        GameObject* go_ddol_act = make_go(-1, "S19DdolActive");
        auto* anim_ddol_act = new Animator();
        go_ddol_act->add_component(anim_ddol_act, false);
        Texture2D* tex_ddol_act_clip = make_tex(16, 16, "s19_ddol_act_clip");
        anim_ddol_act->controller = make_clip_ctrl(tex_ddol_act_clip, 2);
        auto* sr_ddol_act = new SpriteRenderer();
        go_ddol_act->add_component(sr_ddol_act, false);
        Texture2D* tex_ddol_act_sr = make_tex(16, 16, "s19_ddol_act_sr");
        sr_ddol_act->sprite = make_sprite(tex_ddol_act_sr);

        // Inactive non-UI DontDestroyOnLoad Animator (must be skipped under RADICAL_PREWARM_ACTIVE_ONLY=1).
        GameObject* go_ddol_inact = make_go(-1, "S19DdolInactive");
        go_ddol_inact->set_active_self(false);
        auto* anim_ddol_inact = new Animator();
        go_ddol_inact->add_component(anim_ddol_inact, false);
        Texture2D* tex_ddol_inact_clip = make_tex(16, 16, "s19_ddol_inact_clip");
        anim_ddol_inact->controller = make_clip_ctrl(tex_ddol_inact_clip, 3);

        // Speculative first-use Texture2D root (must still upload under RADICAL_PREWARM_ACTIVE_ONLY=1).
        Texture2D* tex_spec_first_use = make_tex(16, 16, "s19_spec_first_use");

        radical::test::set_env("RADICAL_PREWARM_ACTIVE_ONLY", "1");
        const ScenePrewarmStats s19 = prewarm_scene_textures(19);
        const ScenePrewarmStats s19_spec =
            prewarm_objects_textures({tex_spec_first_use}, 19, /*speculative_roots=*/true);
        radical::test::set_env("RADICAL_PREWARM_ACTIVE_ONLY", "0");

        expect(s19.textures_uploaded == 2 && tex_act->tex != nullptr && tex_inact->tex == nullptr,
               "RADICAL_PREWARM_ACTIVE_ONLY=1 uploads active scene + active DDOL Animator and skips inactive Animator");
        expect(tex_ddol_act_clip->tex != nullptr && tex_ddol_act_sr->tex == nullptr &&
                   tex_ddol_inact_clip->tex == nullptr,
               "RADICAL_PREWARM_ACTIVE_ONLY=1 prewarms active non-UI DDOL Animator without walking sibling renderers or inactive DDOL");
        expect(s19_spec.textures_uploaded == 1 && tex_spec_first_use->tex != nullptr,
               "RADICAL_PREWARM_ACTIVE_ONLY=1 preserves speculative_roots=true first-use Texture2D preloads");

        player::destroy_immediate(go_ddol_act);
        player::destroy_immediate(go_ddol_inact);
        flush_graveyard();
    }

    // 19. Post-Start prewarm dedup: skips full scene re-walk when nothing changed after Pass 1,
    //     and walks only newly activated (including DontDestroyOnLoad subtrees) or newly created objects.
    {
        Texture2D* tex_pass1 = make_tex(16, 16, "s20_pass1");
        Texture2D* tex_act_later = make_tex(16, 16, "s20_act_later");
        Texture2D* tex_ddol_child = make_tex(16, 16, "s20_ddol_child");
        GameObject* go_inact = nullptr;

        const int32_t h1 = player::load_scene_for_test("PrewarmDedupIdle", 1,
            [&](std::vector<GameObject*>& gos, std::vector<Object*>&) {
                GameObject* a = make_go(0, "ActivePass1");
                auto* sr = new SpriteRenderer();
                sr->sprite = make_sprite(tex_pass1);
                a->add_component(sr, false);
                gos.push_back(a);

                go_inact = make_go(0, "InactiveWait");
                go_inact->set_active_self(false);
                auto* sr2 = new SpriteRenderer();
                sr2->sprite = make_sprite(tex_act_later);
                go_inact->add_component(sr2, false);
                gos.push_back(go_inact);
            });
        expect(tex_pass1->tex != nullptr && tex_act_later->tex == nullptr,
               "post-start dedup: Pass 1 uploads active texture only");
        // No activations/creations after Pass 1 -> Pass 2 visits 0 objects.
        const size_t idle_visited = player::run_post_start_prewarm_for_test();
        expect(idle_visited == 0, "post-start dedup: Pass 2 visits 0 objects when nothing changed");

        // Second scene: activate an inactive GO + a DontDestroyOnLoad parent with active child -> Pass 2 uploads both.
        GameObject* ddol_root = make_go(-1, "DdolPreloader");
        ddol_root->set_active_self(false);
        GameObject* ddol_child = make_go(-1, "DdolChild");
        ddol_child->transform()->set_parent(ddol_root->transform(), false);
        auto* sr_ddol = new SpriteRenderer();
        sr_ddol->sprite = make_sprite(tex_ddol_child);
        ddol_child->add_component(sr_ddol, false);

        GameObject* go_s2_inact = nullptr;
        Texture2D* tex_s2_inact = make_tex(16, 16, "s21_inact");
        Texture2D* tex_s2_new = make_tex(16, 16, "s21_new");
        const int32_t h2 = player::load_scene_for_test("PrewarmDedupDirty", 1,
            [&](std::vector<GameObject*>& gos, std::vector<Object*>&) {
                go_s2_inact = make_go(0, "S2Inactive");
                go_s2_inact->set_active_self(false);
                auto* sr = new SpriteRenderer();
                sr->sprite = make_sprite(tex_s2_inact);
                go_s2_inact->add_component(sr, false);
                gos.push_back(go_s2_inact);
            });
        player::set_active(go_s2_inact, true);
        player::set_active(ddol_root, true);
        GameObject* go_new = make_go(h2, "CreatedAfterLoad");
        auto* sr_new = new SpriteRenderer();
        sr_new->sprite = make_sprite(tex_s2_new);
        go_new->add_component(sr_new, false);

        const size_t dirty_visited = player::run_post_start_prewarm_for_test();
        expect(dirty_visited > 0 && tex_s2_inact->tex != nullptr && tex_ddol_child->tex != nullptr &&
                   tex_s2_new->tex != nullptr,
               "post-start dedup: Pass 2 uploads newly activated scene GO, DontDestroyOnLoad subtree, and created GO");

        player::unload_scene_runtime(h2);
        player::unload_scene_runtime(h1);
        player::destroy_immediate(ddol_root);
        flush_graveyard();
    }

    // 20. Post-Start prewarm dirty tracking on existing active renderers/materials/canvas renderers:
    //     Assigning BOTH an already-loaded sprite/texture AND a newly created sprite to unrelated
    //     existing active renderers (not stored in any MonoBehaviour field) during PendingPostStartPrewarm
    //     marks those destinations dirty so Pass 2 prewarms them without walking the whole scene.
    {
        auto set_sr_sprite = reinterpret_cast<void (*)(intptr_t, intptr_t)>(
            icalls::registered_for_test("UnityEngine.SpriteRenderer::set_sprite_Injected(System.IntPtr,System.IntPtr)"));
        auto set_mat_tex = reinterpret_cast<void (*)(intptr_t, int32_t, intptr_t)>(
            icalls::registered_for_test(
                "UnityEngine.Material::SetTextureImpl_Injected(System.IntPtr,System.Int32,System.IntPtr)"));
        auto set_cr_tex = reinterpret_cast<void (*)(intptr_t, intptr_t)>(
            icalls::registered_for_test("UnityEngine.CanvasRenderer::SetTexture_Injected(System.IntPtr,System.IntPtr)"));
        auto set_cr_pop_mat = reinterpret_cast<void (*)(intptr_t, intptr_t, int32_t)>(
            icalls::registered_for_test(
                "UnityEngine.CanvasRenderer::SetPopMaterial_Injected(System.IntPtr,System.IntPtr,System.Int32)"));
        auto set_rend_mat = reinterpret_cast<void (*)(intptr_t, intptr_t)>(
            icalls::registered_for_test("UnityEngine.Renderer::SetMaterial_Injected(System.IntPtr,System.IntPtr)"));
        expect(set_sr_sprite && set_mat_tex && set_cr_tex && set_cr_pop_mat && set_rend_mat,
               "post-start destination icalls registered");

        // Pre-existing loaded assets created BEFORE scene load (no class generation bump on assignment).
        Texture2D* tex_preloaded_sp = make_tex(16, 16, "s22_preloaded_sp");
        Sprite* sp_preloaded = make_sprite(tex_preloaded_sp);
        Texture2D* tex_preloaded_mat = make_tex(16, 16, "s22_preloaded_mat");
        Texture2D* tex_preloaded_cr = make_tex(16, 16, "s22_preloaded_cr");
        Texture2D* tex_preloaded_cr_pop = make_tex(16, 16, "s22_preloaded_cr_pop");
        auto* mat_preloaded_cr_pop = new Material();
        mat_preloaded_cr_pop->props.set_texture(property_id("_MainTex"), tex_preloaded_cr_pop);
        Texture2D* tex_preloaded_rm = make_tex(16, 16, "s22_preloaded_rm");
        auto* mat_preloaded_rm = new Material();
        mat_preloaded_rm->props.set_texture(property_id("_MainTex"), tex_preloaded_rm);

        SpriteRenderer* sr_existing_pre = nullptr;
        SpriteRenderer* sr_existing_new = nullptr;
        Material* mat_existing = nullptr;
        CanvasRenderer* cr_existing = nullptr;
        MeshRenderer* mr_existing = nullptr;

        const int32_t h_mut = player::load_scene_for_test("PrewarmMutatedDest", 1,
            [&](std::vector<GameObject*>& gos, std::vector<Object*>&) {
                // Add 40 unrelated existing scene objects to prove Pass 2 stays targeted.
                for (int i = 0; i < 40; ++i) {
                    GameObject* pad = make_go(0, "UnrelatedPad");
                    gos.push_back(pad);
                }
                GameObject* g1 = make_go(0, "ExistingSRPre");
                sr_existing_pre = new SpriteRenderer();
                g1->add_component(sr_existing_pre, false);
                gos.push_back(g1);

                GameObject* g2 = make_go(0, "ExistingSRNew");
                sr_existing_new = new SpriteRenderer();
                g2->add_component(sr_existing_new, false);
                gos.push_back(g2);

                GameObject* g3 = make_go(0, "ExistingMatMR");
                auto* mr3 = new MeshRenderer();
                mat_existing = new Material();
                mr3->push_shared_material(mat_existing);
                g3->add_component(mr3, false);
                gos.push_back(g3);

                GameObject* g4 = make_go(0, "ExistingCR");
                cr_existing = new CanvasRenderer();
                g4->add_component(cr_existing, false);
                gos.push_back(g4);

                GameObject* g5 = make_go(0, "ExistingMRSetMat");
                mr_existing = new MeshRenderer();
                g5->add_component(mr_existing, false);
                gos.push_back(g5);
            });

        // Newly created sprite during Start() assigned to unrelated existing active SpriteRenderer.
        Texture2D* tex_created_sp = make_tex(16, 16, "s22_created_sp");
        Sprite* sp_created = make_sprite(tex_created_sp);

        expect(tex_preloaded_sp->tex == nullptr && tex_created_sp->tex == nullptr &&
                   tex_preloaded_mat->tex == nullptr && tex_preloaded_cr->tex == nullptr &&
                   tex_preloaded_cr_pop->tex == nullptr && tex_preloaded_rm->tex == nullptr,
               "post-start destination test: none of the mutated textures uploaded during Pass 1");

        if (set_sr_sprite && set_mat_tex && set_cr_tex && set_cr_pop_mat && set_rend_mat) {
            set_sr_sprite(intptr_t(sr_existing_pre), intptr_t(sp_preloaded));
            set_sr_sprite(intptr_t(sr_existing_new), intptr_t(sp_created));
            set_mat_tex(intptr_t(mat_existing), property_id("_MainTex"), intptr_t(tex_preloaded_mat));
            set_cr_tex(intptr_t(cr_existing), intptr_t(tex_preloaded_cr));
            set_cr_pop_mat(intptr_t(cr_existing), intptr_t(mat_preloaded_cr_pop), 0);
            set_rend_mat(intptr_t(mr_existing), intptr_t(mat_preloaded_rm));
        }

        const size_t mut_visited = player::run_post_start_prewarm_for_test();
        expect(mut_visited > 0 && mut_visited < 30,
               "post-start destination test: Pass 2 walks only mutated destinations (not 40 unrelated pads)");
        expect(tex_preloaded_sp->tex != nullptr,
               "post-start destination test: already-loaded sprite assigned to existing SpriteRenderer is prewarmed");
        expect(tex_created_sp->tex != nullptr,
               "post-start destination test: newly created sprite assigned to existing SpriteRenderer is prewarmed");
        expect(tex_preloaded_mat->tex != nullptr,
               "post-start destination test: Material.SetTexture on existing Material is prewarmed");
        expect(tex_preloaded_cr->tex != nullptr,
               "post-start destination test: CanvasRenderer.SetTexture on existing CanvasRenderer is prewarmed");
        expect(tex_preloaded_cr_pop->tex != nullptr,
               "post-start destination test: CanvasRenderer.SetPopMaterial unique texture is prewarmed");
        expect(tex_preloaded_rm->tex != nullptr,
               "post-start destination test: Renderer.SetMaterial on existing Renderer is prewarmed");

        player::unload_scene_runtime(h_mut);
        flush_graveyard();
    }

    // 21. Post-Start dirty ID deduplication before the 4096 cap & overflow fallback preserving
    //     active DontDestroyOnLoad SpriteRenderer/CanvasRenderer destination coverage.
    {
        auto set_sr_sprite = reinterpret_cast<void (*)(intptr_t, intptr_t)>(
            icalls::registered_for_test("UnityEngine.SpriteRenderer::set_sprite_Injected(System.IntPtr,System.IntPtr)"));
        auto set_cr_tex = reinterpret_cast<void (*)(intptr_t, intptr_t)>(
            icalls::registered_for_test("UnityEngine.CanvasRenderer::SetTexture_Injected(System.IntPtr,System.IntPtr)"));

        // 21a. 5000 duplicate notifications on the same SpriteRenderer must NOT blow the 4096 cap.
        Texture2D* tex_dup_a = make_tex(16, 16, "s23_dup_a");
        Sprite* sp_dup_a = make_sprite(tex_dup_a);
        Texture2D* tex_dup_b = make_tex(16, 16, "s23_dup_b");
        Sprite* sp_dup_b = make_sprite(tex_dup_b);
        SpriteRenderer* sr_dup = nullptr;
        const int32_t h_dedup = player::load_scene_for_test("PrewarmDedupCap", 1,
            [&](std::vector<GameObject*>& gos, std::vector<Object*>&) {
                for (int i = 0; i < 40; ++i) gos.push_back(make_go(0, "DedupPad"));
                GameObject* g = make_go(0, "DedupSR");
                sr_dup = new SpriteRenderer();
                g->add_component(sr_dup, false);
                gos.push_back(g);
            });
        for (int i = 0; i < 5000; ++i) {
            set_sr_sprite(intptr_t(sr_dup), intptr_t((i & 1) ? sp_dup_a : sp_dup_b));
        }
        const size_t dedup_visited = player::run_post_start_prewarm_for_test();
        expect(dedup_visited > 0 && dedup_visited < 20 && tex_dup_a->tex != nullptr,
               "post-start dedup cap: 5000 duplicate notifications do not trigger full-scene overflow");
        player::unload_scene_runtime(h_dedup);

        // 21b. 4097+ distinct notifications trigger overflow fallback while STILL prewarming active
        //      DontDestroyOnLoad SpriteRenderer and CanvasRenderer destinations mutated past the cap.
        GameObject* go_ddol_sr = make_go(-1, "DdolOverflowSR");
        auto* sr_ddol_ov = new SpriteRenderer();
        go_ddol_sr->add_component(sr_ddol_ov, false);
        GameObject* go_ddol_cr = make_go(-1, "DdolOverflowCR");
        auto* cr_ddol_ov = new CanvasRenderer();
        go_ddol_cr->add_component(cr_ddol_ov, false);
        Texture2D* tex_ddol_ov_sr = make_tex(16, 16, "s23_ddol_ov_sr");
        Sprite* sp_ddol_ov = make_sprite(tex_ddol_ov_sr);
        Texture2D* tex_ddol_ov_cr = make_tex(16, 16, "s23_ddol_ov_cr");

        std::vector<Material*> filler_mats;
        filler_mats.reserve(4096);
        for (int i = 0; i < 4096; ++i) filler_mats.push_back(new Material());

        const int32_t h_ov = player::load_scene_for_test("PrewarmOverflowDDOL", 1,
            [&](std::vector<GameObject*>& gos, std::vector<Object*>&) {
                for (int i = 0; i < 10; ++i) gos.push_back(make_go(0, "OvPad"));
            });
        // Fill all 4096 tracked slots with distinct materials first, then notify DDOL destinations as #4097/#4098.
        for (Material* fm : filler_mats) player::note_post_start_prewarm_dirty(fm);
        set_sr_sprite(intptr_t(sr_ddol_ov), intptr_t(sp_ddol_ov));
        set_cr_tex(intptr_t(cr_ddol_ov), intptr_t(tex_ddol_ov_cr));

        const size_t ov_visited = player::run_post_start_prewarm_for_test();
        expect(ov_visited >= 10 && tex_ddol_ov_sr->tex != nullptr && tex_ddol_ov_cr->tex != nullptr,
               "post-start overflow: 4097+ distinct notifications preserve active DDOL SpriteRenderer & CanvasRenderer coverage");

        player::unload_scene_runtime(h_ov);
        player::destroy_immediate(go_ddol_sr);
        player::destroy_immediate(go_ddol_cr);
        for (Material* fm : filler_mats) retire_object(fm);
        flush_graveyard();
    }

    set_device_for_test(nullptr);
    if (g_failures) {
        std::fprintf(stderr, "scene_prewarm_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("PASS: scene_prewarm_test\n");
    return 0;
}
