// Headless unit tests for RectTransformUtility.PixelAdjustRect / PixelAdjustPoint and Unity's
// pixel-perfect screen-space Canvas transform-change -> OnRectTransformDimensionsChange notification.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <vector>

#include "core/object.h"
#include "player/player.h"
#include "render/ui.h"
#include "scripting/icalls.h"

namespace {

using namespace radical;
using namespace radical::render;

int g_failures = 0;

void expect(bool cond, const char* what) {
    std::printf("%s: %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) g_failures++;
}

bool near(float a, float b, float eps = 1e-3f) { return std::fabs(a - b) <= eps; }

bool rect_near(const Rect& a, const Rect& b, float eps = 1e-3f) {
    return near(a.x, b.x, eps) && near(a.y, b.y, eps) && near(a.width, b.width, eps) && near(a.height, b.height, eps);
}

bool rect_zero(const Rect& r) { return r.x == 0.0f && r.y == 0.0f && r.width == 0.0f && r.height == 0.0f; }
bool vec_zero(const Vector2& v) { return v.x == 0.0f && v.y == 0.0f; }

template <class Fn>
Fn get_icall(const char* name) {
    void* p = icalls::registered_for_test(name);
    if (!p) {
        std::printf("FAIL: missing icall %s\n", name);
        g_failures++;
    }
    return reinterpret_cast<Fn>(p);
}

std::vector<int32_t> g_dims_self;
std::vector<int32_t> g_dims_child;

void observe_dims(int32_t id, DimensionMessage msg) {
    if (msg == DimensionMessage::Self) g_dims_self.push_back(id);
    else g_dims_child.push_back(id);
}

RectTransform* make_rt(Transform* parent, const char* name, Vector2 pos, Vector2 size, Vector3 scale = {1, 1, 1},
                       float rot_z_deg = 0.0f) {
    auto* go = new GameObject();
    go->name = name;
    auto* rt = new RectTransform();
    go->add_component(rt);
    rt->anchor_min = rt->anchor_max = {0.5f, 0.5f};
    rt->pivot = {0.5f, 0.5f};
    rt->anchored_position = pos;
    rt->size_delta = size;
    rt->local_scale = scale;
    if (rot_z_deg != 0.0f) {
        const float rad = rot_z_deg * 3.14159265358979323846f / 180.0f;
        rt->local_rotation = {0.0f, 0.0f, std::sin(rad * 0.5f), std::cos(rad * 0.5f)};
    }
    if (parent) rt->set_parent(parent, false);
    return rt;
}

Canvas* make_canvas(const char* name, int32_t mode, float sf, bool pp, Transform* parent = nullptr) {
    auto* rt = make_rt(parent, name, {0, 0}, {320, 180});
    auto* c = new Canvas();
    c->render_mode = mode;
    c->scale_factor = sf;
    c->pixel_perfect = pp;
    rt->game_object->add_component(c);
    sync_canvas_enable_order(c);
    return c;
}

MonoBehaviour* add_script(GameObject* go, bool with_cr) {
    if (with_cr) go->add_component(new CanvasRenderer());
    auto* mb = new MonoBehaviour();
    mb->did_awake = true;
    go->add_component(mb);
    return mb;
}

}  // namespace

int main() {
    player::state.screen_width = 320;
    player::state.screen_height = 180;

    using AdjustRectFn = void (*)(intptr_t, intptr_t, Rect*);
    using AdjustPointFn = void (*)(const Vector2*, intptr_t, intptr_t, Vector2*);
    auto adj_rect = get_icall<AdjustRectFn>(
        "UnityEngine.RectTransformUtility::PixelAdjustRect_Injected(System.IntPtr,System.IntPtr,UnityEngine.Rect&)");
    auto adj_point = get_icall<AdjustPointFn>(
        "UnityEngine.RectTransformUtility::PixelAdjustPoint_Injected(UnityEngine.Vector2&,System.IntPtr,System.IntPtr,"
        "UnityEngine.Vector2&)");
    if (g_failures) return 1;

    auto ptr = [](Object* o) { return reinterpret_cast<intptr_t>(o); };
    auto call_rect = [&](RectTransform* rt, Canvas* c) {
        Rect out{99, 99, 99, 99};
        adj_rect(ptr(rt), ptr(c), &out);
        return out;
    };
    auto call_pt = [&](Vector2 p, Transform* t, Canvas* c) {
        Vector2 out{99, 99};
        adj_point(&p, ptr(t), ptr(c), &out);
        return out;
    };

    // 1. Singular / zero-scale axes (self and ancestor, including Z-only zero) and NaN/Inf scales.
    {
        Canvas* c = make_canvas("C_Zero", 0, 1.0f, true);
        Transform* root = c->game_object->transform();
        const Vector2 pos{3.25f, 5.25f}, sz{100.0f, 80.0f}, pt{12.25f, -45.75f};

        const Vector3 zero_scales[] = {
            {0, 0, 0}, {0, 0, 1}, {0, 1, 1}, {1, 0, 1}, {1, 1, 0},
            {std::numeric_limits<float>::quiet_NaN(), 1, 1},
            {std::numeric_limits<float>::infinity(), 1, 1},
        };
        bool all_self_zero = true;
        bool all_anc_zero = true;
        for (const Vector3& sc : zero_scales) {
            auto* rt = make_rt(root, "s", pos, sz, sc);
            if (!rect_zero(call_rect(rt, c)) || !vec_zero(call_pt(pt, rt, c))) all_self_zero = false;
            auto* anc = make_rt(root, "anc", {1.25f, 2.25f}, {10, 10}, sc);
            auto* ch = make_rt(anc, "ch", pos, sz, {1, 1, 1});
            if (!rect_zero(call_rect(ch, c)) || !vec_zero(call_pt(pt, ch, c))) all_anc_zero = false;
        }
        expect(all_self_zero, "self zero-axis / NaN / Inf scales return Rect(0,0,0,0) and Vector2(0,0)");
        expect(all_anc_zero, "ancestor zero-axis / NaN / Inf scales return Rect(0,0,0,0) and Vector2(0,0)");
    }

    // 2. Tiny scales (including 1e-20 without float32 determinant underflow), negative scales, rotations,
    //    sub-pixel collapse (+1 canvas unit), zero size, negative size.
    {
        Canvas* c05 = make_canvas("C_05", 0, 0.5f, true);
        Canvas* c15 = make_canvas("C_15", 0, 1.5f, true);
        const Vector2 pos{3.25f, 5.25f}, sz{100.0f, 80.0f};

        auto* rt_tiny = make_rt(c05->game_object->transform(), "tiny", pos, sz, {1e-20f, 1e-20f, 1.0f});
        Rect r_tiny = call_rect(rt_tiny, c05);
        expect(std::isfinite(r_tiny.x) && std::isfinite(r_tiny.width) && r_tiny.width > 0.0f,
               "tiny uniform scale 1e-20 stays finite (no premature float32 det underflow)");

        auto* rt_sub05 = make_rt(c05->game_object->transform(), "sub05", pos, {0.1f, 0.1f}, {0.01f, 0.01f, 1.0f});
        Rect r_sub05 = call_rect(rt_sub05, c05);
        expect(rect_near(r_sub05, {75.0f, 75.0f, 100.0f, 100.0f}, 1e-2f),
               "sub-pixel collapse at sf=0.5, scale=0.01 expands by 1 canvas unit (width=100)");

        auto* rt_sub15 = make_rt(c15->game_object->transform(), "sub15", pos, {0.1f, 0.1f}, {0.01f, 0.01f, 1.0f});
        Rect r_sub15 = call_rect(rt_sub15, c15);
        expect(near(r_sub15.width, 100.0f, 1e-1f) && near(r_sub15.height, 100.0f, 1e-1f),
               "sub-pixel collapse at sf=1.5, scale=0.01 expands by 1 canvas unit (width=100)");

        auto* rt_sz0 = make_rt(c05->game_object->transform(), "sz0", pos, {0, 0});
        Rect r_sz0 = call_rect(rt_sz0, c05);
        expect(r_sz0.width == 0.0f && r_sz0.height == 0.0f, "zero-size rect stays zero width/height");

        auto* rt_neg_sz = make_rt(c05->game_object->transform(), "negsz", pos, {-10.0f, -10.0f});
        Rect r_neg_sz = call_rect(rt_neg_sz, c05);
        expect(near(r_neg_sz.width, -10.0f) && near(r_neg_sz.height, -10.0f),
               "negative rect size preserves negative width/height");

        auto* rt_neg_sc = make_rt(c05->game_object->transform(), "negsc", pos, sz, {-1, 1, 1});
        Rect r_neg_sc = call_rect(rt_neg_sc, c05);
        expect(near(r_neg_sc.width, 100.0f) && near(r_neg_sc.height, 80.0f),
               "negative X scale preserves positive rect dimensions");

        auto* rt_rot = make_rt(c15->game_object->transform(), "rot45", pos, sz, {1, 1, 1}, 45.0f);
        Rect r_rot = call_rect(rt_rot, c15);
        expect(near(r_rot.width, 100.0f, 1.0f) && near(r_rot.height, 80.0f, 1.0f),
               "rotated element snaps cleanly around original size");

        // Non-0.5 pivot rotated 45 deg: Unity snaps the four edge midpoints (verified in Unity 6000.3.23f1).
        Canvas* c10 = make_canvas("C_10", 0, 1.0f, true);
        auto* rt_rot_piv = make_rt(c10->game_object->transform(), "rot45piv", pos, sz, {1, 1, 1}, 45.0f);
        rt_rot_piv->pivot = {0.25f, 0.75f};
        Rect r_rot_piv = call_rect(rt_rot_piv, c10);
        expect(rect_near(r_rot_piv, {-25.1023f, -59.3970f, 99.7021f, 79.1960f}, 1e-3f),
               "rotated non-0.5-pivot element matches Unity 4-edge-midpoint snapping");
    }

    // 3. pixelPerfect=false, nested overridePixelPerfect, WorldSpace, null canvas return unadjusted.
    {
        Canvas* c_on = make_canvas("C_On", 0, 0.5f, true);
        Canvas* c_off = make_canvas("C_Off", 0, 1.0f, false);
        Canvas* c_world = make_canvas("C_World", 2, 1.0f, true);
        Canvas* n_off = make_canvas("N_Off", 0, 1.0f, false, c_on->game_object->transform());
        n_off->override_pixel_perfect = true;
        Canvas* n_on = make_canvas("N_On", 0, 1.0f, true, c_off->game_object->transform());
        n_on->override_pixel_perfect = true;

        const Vector2 pos{3.25f, 5.25f}, sz{50.0f, 50.0f}, pt{12.25f, -45.75f};
        auto* rt_off = make_rt(c_off->game_object->transform(), "r_off", pos, sz);
        auto* rt_world = make_rt(c_world->game_object->transform(), "r_w", pos, sz);
        auto* rt_noff = make_rt(n_off->game_object->transform(), "r_noff", pos, sz);
        auto* rt_non = make_rt(n_on->game_object->transform(), "r_non", pos, sz);

        expect(rect_near(call_rect(rt_off, c_off), rt_off->rect(), 1e-6f) &&
                   near(call_pt(pt, rt_off, c_off).x, pt.x, 1e-6f),
               "pixelPerfect=false returns unadjusted rect and point");
        expect(rect_near(call_rect(rt_world, c_world), rt_world->rect(), 1e-6f),
               "WorldSpace canvas returns unadjusted rect");
        expect(rect_near(call_rect(rt_off, nullptr), rt_off->rect(), 1e-6f),
               "null canvas returns unadjusted rect");
        expect(rect_near(call_rect(rt_noff, n_off), rt_noff->rect(), 1e-6f),
               "nested overridePixelPerfect=true, pixelPerfect=false returns unadjusted rect");
        expect(!rect_near(call_rect(rt_non, n_on), rt_non->rect(), 1e-3f),
               "nested overridePixelPerfect=true, pixelPerfect=true adjusts rect");
    }

    // 4. Pixel-perfect Canvas transform-change -> OnRectTransformDimensionsChange notification.
    {
        set_dimensions_change_observer_for_test(observe_dims);

        Canvas* pp = make_canvas("LivePP", 0, 1.0f, true);
        auto* par = make_rt(pp->game_object->transform(), "ParNoCR", {0, 0}, {100, 100});
        par->send_child_dimensions_change = true;
        auto* par_mb = add_script(par->game_object, false);

        auto* light = make_rt(par, "Light", {0, 0}, {100, 100}, {0, 0, 0});
        auto* glow = make_rt(light, "Glow", {0, 0}, {100, 100});
        auto* glow_mb = add_script(glow->game_object, true);
        auto* glow_ch = make_rt(glow, "GlowChild", {0, 0}, {40, 40});
        auto* glow_ch_mb = add_script(glow_ch->game_object, true);

        Canvas* non_pp = make_canvas("LiveNonPP", 0, 1.0f, false);
        auto* non_pp_rt = make_rt(non_pp->game_object->transform(), "NonPPCR", {0, 0}, {50, 50});
        auto* non_pp_mb = add_script(non_pp_rt->game_object, true);

        Canvas* nested_on = make_canvas("LiveNestedOn", 0, 1.0f, true, non_pp->game_object->transform());
        nested_on->override_pixel_perfect = true;
        auto* nested_on_rt = make_rt(nested_on->game_object->transform(), "NestedOnCR", {0, 0}, {50, 50});
        auto* nested_on_mb = add_script(nested_on_rt->game_object, true);

        Canvas* nested_off = make_canvas("LiveNestedOff", 0, 1.0f, false, pp->game_object->transform());
        nested_off->override_pixel_perfect = true;
        auto* nested_off_rt = make_rt(nested_off->game_object->transform(), "NestedOffCR", {0, 0}, {50, 50});
        auto* nested_off_mb = add_script(nested_off_rt->game_object, true);

        Canvas* world_pp = make_canvas("LiveWorldPP", 2, 1.0f, true);
        auto* world_rt = make_rt(world_pp->game_object->transform(), "WorldCR", {0, 0}, {50, 50});
        auto* world_mb = add_script(world_rt->game_object, true);
        (void)par_mb;
        (void)non_pp_mb;
        (void)nested_off_mb;
        (void)world_mb;

        // Initial frame: baseline sync (step 6, after willRenderCanvases) must not fire spurious dims
        // (step 1's initial root-canvas drive from last_driven=-1..320x180 fires before willRenderCanvases).
        set_prepare_canvas_callback_for_test([](int stage) {
            if (stage == 1) {
                g_dims_self.clear();
                g_dims_child.clear();
            }
        });
        g_dims_self.clear();
        g_dims_child.clear();
        prepare_canvases();
        set_prepare_canvas_callback_for_test(nullptr);
        expect(g_dims_self.empty() && g_dims_child.empty(),
               "initial pixel-perfect canvas sync (post-willRenderCanvases) fires no spurious dims");

        // MomLight transition: Light.localScale (0,0,0) -> (1,1,1).
        light->local_scale = {1, 1, 1};
        light->mark_transform_changed();
        g_dims_self.clear();
        g_dims_child.clear();
        prepare_canvases();
        expect(g_dims_self.size() == 2 && g_dims_self[0] == glow_mb->instance_id &&
                   g_dims_self[1] == glow_ch_mb->instance_id && g_dims_child.empty(),
               "Light scale (0,0,0)->(1,1,1) notifies CanvasRenderer descendants in pre-order (no non-CR, no Child)");

        // Steady frame: no moves -> no notifications.
        g_dims_self.clear();
        prepare_canvases();
        expect(g_dims_self.empty(), "steady pixel-perfect canvas fires nothing");

        // Non-pp, nested-off, world-pp vs nested-on.
        non_pp_rt->local_scale = {2, 2, 1};
        non_pp_rt->mark_transform_changed();
        nested_off_rt->local_scale = {2, 2, 1};
        nested_off_rt->mark_transform_changed();
        nested_on_rt->local_scale = {2, 2, 1};
        nested_on_rt->mark_transform_changed();
        world_rt->local_scale = {2, 2, 1};
        world_rt->mark_transform_changed();
        g_dims_self.clear();
        prepare_canvases();
        expect(g_dims_self.size() == 1 && g_dims_self[0] == nested_on_mb->instance_id,
               "only nested overridePixelPerfect=true canvas fires; non-pp, nested-off, and world-pp do not");

        // Same-frame round-trip 1 -> 0 -> 1 still notifies.
        glow_ch->local_scale = {0, 0, 0};
        glow_ch->mark_transform_changed();
        glow_ch->local_scale = {1, 1, 1};
        glow_ch->mark_transform_changed();
        g_dims_self.clear();
        prepare_canvases();
        expect(g_dims_self.size() == 1 && g_dims_self[0] == glow_ch_mb->instance_id,
               "same-frame scale roundtrip 1->0->1 still notifies CanvasRenderer");

        // Moving while canvas is disabled does not fire when re-enabled.
        pp->enabled = false;
        sync_canvas_enable_order(pp);
        par->anchored_position = {10, 0};
        par->mark_transform_changed();
        g_dims_self.clear();
        prepare_canvases();
        expect(g_dims_self.empty(), "disabled pixel-perfect canvas does not notify");
        pp->enabled = true;
        sync_canvas_enable_order(pp);
        g_dims_self.clear();
        prepare_canvases();
        expect(g_dims_self.empty(), "re-enabling pixel-perfect canvas re-baselines without stale notification");

        set_dimensions_change_observer_for_test(nullptr);
    }

    flush_graveyard();
    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
