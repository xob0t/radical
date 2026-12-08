// Scene-scoped texture and device working-set prewarming (render/scene_prewarm.h).
#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

#include "animation/data.h"
#include "core/object.h"
#include "gfx/device.h"
#include "particles/particles.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "render/scene_prewarm.h"
#include "render/sprite.h"
#include "render/tilemap.h"
#include "render/ui.h"
#include "test_env.h"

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

struct DummyTex : gfx::Texture {};
struct DummyBuf : gfx::Buffer {};
struct DummyProg : gfx::Program {};

class TrackingDevice final : public gfx::Device {
public:
    int textures_created = 0;
    int prewarm_calls = 0;
    size_t prewarm_bytes = 0;
    bool prewarm_before_first_texture = true;
    bool allow_prewarm = true;
    size_t max_single_prewarm_bytes = SIZE_MAX;

    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& desc, const void*, size_t) override {
        if (prewarm_calls == 0) prewarm_before_first_texture = false;
        textures_created++;
        auto t = std::make_unique<DummyTex>();
        t->desc = desc;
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
    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void draw(const gfx::DrawCall&) override {}
    void backbuffer_size(int& w, int& h) const override {
        w = 960;
        h = 544;
    }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}

    size_t prewarm_texture_working_set(size_t additional_bytes) override {
        prewarm_calls++;
        prewarm_bytes += additional_bytes;
        return additional_bytes;
    }
    bool can_prewarm_textures(size_t next_bytes = 0) const override {
        return allow_prewarm && next_bytes <= max_single_prewarm_bytes;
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

int main() {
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

    // 6. C-heap reserve check: skip decode exceeding free_heap - 24 MiB, stop completely at <= 24 MiB.
    set_prewarm_c_heap_probe_for_test(&fake_c_heap_probe);
    GameObject* go_s5_big = make_go(5, "CHeapBig");
    auto* sr_s5_big = new SpriteRenderer();
    go_s5_big->add_component(sr_s5_big, false);
    Texture2D* tex_s5_big = make_tex(512, 512, "cheap_big");  // 1 MiB RGBA -> 2 MiB conservative decode cost
    sr_s5_big->sprite = make_sprite(tex_s5_big);
    GameObject* go_s5_small = make_go(5, "CHeapSmall");
    auto* sr_s5_small = new SpriteRenderer();
    go_s5_small->add_component(sr_s5_small, false);
    Texture2D* tex_s5_small = make_tex(16, 16, "cheap_small");  // 1 KiB RGBA -> 2 KiB conservative decode cost
    sr_s5_small->sprite = make_sprite(tex_s5_small);
    g_fake_c_heap_free = int64_t(24 * 1024 * 1024) + 64 * 1024;  // 64 KiB above 24 MiB reserve
    const ScenePrewarmStats s5 = prewarm_scene_textures(5);
    expect(s5.textures_uploaded == 1 && tex_s5_big->tex == nullptr && tex_s5_small->tex != nullptr,
           "C-heap check skips large decode while admitting small texture within reserve");
    g_fake_c_heap_free = int64_t(20 * 1024 * 1024);  // below 24 MiB reserve
    const ScenePrewarmStats s5_low = prewarm_scene_textures(5);
    expect(s5_low.textures_uploaded == 0 && tex_s5_big->tex == nullptr,
           "C-heap below 24 MiB reserve stops optional prewarm uploads");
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

    set_device_for_test(nullptr);
    if (g_failures) {
        std::fprintf(stderr, "scene_prewarm_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("PASS: scene_prewarm_test\n");
    return 0;
}
