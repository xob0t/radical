// Headless tests of the Animator (animation/animator.cpp), linked against the whole runtime with no managed runtime
// loaded. Controllers and clips are built in memory in Unity's runtime form (animation/data.h):
// - a trigger fires its transition once and is consumed by it;
// - an exit-time transition with a fixed duration blends back, and write-defaults restores what the old state drove;
// - a sprite swap through pptrCurveMapping follows the clip's time, looping;
// - an AnimationEvent fires exactly once per crossing, across loop wraps and large steps;
// - a 1D blend tree weighs its clips by the parameter;
// - a root position curve becomes motion (deltaPosition, velocity) when applyRootMotion is set.
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "animation/animation.h"
#include "animation/data.h"
#include "core/object.h"
#include "render/sprite.h"

using namespace radical;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

bool near(float a, float b, float eps = 1e-3f) { return std::fabs(a - b) <= eps; }

int g_events = 0;
std::string g_last_event;
void on_event(GameObject*, const anim::Event& e) {
    g_events++;
    g_last_event = e.function;
}

uint32_t h(const char* s) { return anim::crc32(std::string(s)); }

// One streamed curve's keys (time, value), stepped or linear between them.
void add_streamed_curve(anim::ClipData& d, const std::vector<std::pair<float, float>>& keys, bool linear) {
    const uint32_t curve = uint32_t(d.seg_begin.empty() ? 0 : d.seg_begin.size() - 1);
    if (d.seg_begin.empty()) d.seg_begin.push_back(0);
    d.segs.push_back({-FLT_MAX, 0, 0, 0, keys.front().second});
    for (size_t i = 0; i < keys.size(); i++) {
        float slope = 0;
        if (linear && i + 1 < keys.size())
            slope = (keys[i + 1].second - keys[i].second) / (keys[i + 1].first - keys[i].first);
        d.segs.push_back({keys[i].first, 0, 0, slope, keys[i].second});
    }
    d.seg_begin.push_back(uint32_t(d.segs.size()));
    d.streamed_count = curve + 1;
}

AnimationClip* make_clip(const char* name, float length, bool loop, std::shared_ptr<anim::ClipData> d) {
    auto* c = new AnimationClip();
    c->name = name;
    c->length = length;
    c->loop_time = loop;
    d->start = 0;
    d->stop = length;
    d->loop_time = loop;
    c->data = std::move(d);
    return c;
}

anim::State state(const char* name, uint32_t clip_index) {
    anim::State s;
    s.name_hash = h(name);
    s.full_path_hash = h((std::string("Base Layer.") + name).c_str());
    s.blend_tree_index = {0};
    anim::BlendTree t;
    anim::BlendNode leaf;
    leaf.clip_index = clip_index;
    t.nodes.push_back(leaf);
    s.blend_trees.push_back(t);
    return s;
}

GameObject* make_go(const char* name, Transform* parent) {
    auto* go = new GameObject();
    go->name = name;
    auto* t = new Transform();
    go->add_component(t);
    if (parent) t->set_parent(parent, false);
    return go;
}

void step(int frames, float dt) {
    for (int i = 0; i < frames; i++) anim::update(dt, dt, 1.0f);
}

}  // namespace

int main() {
    anim::set_event_observer_for_test(on_event);

    // The scene: root (Animator) / body (SpriteRenderer).
    GameObject* root = make_go("root", nullptr);
    GameObject* body = make_go("body", root->transform());
    auto* sr = new render::SpriteRenderer();
    body->add_component(sr);
    auto* sprite0 = new render::Sprite();
    auto* sprite1 = new render::Sprite();

    // Idle: loops over 1 s, swaps the body's sprite at 0.5 s, and has an event at 0.25 s.
    auto idle_data = std::make_shared<anim::ClipData>();
    {
        anim::Binding b;
        b.path = h("body");
        b.attribute = 0;
        b.type_id = 212;
        b.custom_type = anim::kCustomSpriteRenderer;
        b.is_pptr = true;
        b.first_curve = 0;
        idle_data->bindings.push_back(b);
        add_streamed_curve(*idle_data, {{0.0f, 0.0f}, {0.5f, 1.0f}}, false);
        idle_data->pptrs.resize(2);
        idle_data->pptr_ids = {sprite0->instance_id, sprite1->instance_id};
        idle_data->pptr_resolved = {1, 1};
        anim::Event e;
        e.time = 0.25f;
        e.function = "OnStep";
        e.message_options = 1;  // DontRequireReceiver: no scripts here
        idle_data->events.push_back(e);
    }
    AnimationClip* idle = make_clip("Idle", 1.0f, true, idle_data);

    // Run: half a second, holds the body's alpha at 0.5.
    auto run_data = std::make_shared<anim::ClipData>();
    {
        anim::Binding b;
        b.path = h("body");
        b.attribute = h("m_Color.a");
        b.type_id = 212;
        b.first_curve = 0;
        run_data->bindings.push_back(b);
        run_data->constants = {0.5f};
    }
    AnimationClip* run = make_clip("Run", 0.5f, false, run_data);

    auto* ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
    ctrl->clips = {idle, run};
    {
        auto d = std::make_shared<anim::ControllerData>();
        anim::Parameter go;
        go.hash = h("Go");
        go.type = anim::kParamTrigger;
        d->parameters.push_back(go);
        anim::Parameter speed;
        speed.hash = h("Speed");
        speed.type = anim::kParamFloat;
        d->parameters.push_back(speed);
        d->layers.push_back(anim::Layer{});
        anim::StateMachine sm;
        anim::State s_idle = state("Idle", 0);
        anim::Transition to_run;
        to_run.destination = 1;
        to_run.conditions.push_back({anim::kIf, h("Go"), 0, 0});
        s_idle.transitions.push_back(to_run);
        anim::State s_run = state("Run", 1);
        anim::Transition back;
        back.destination = 0;
        back.has_exit_time = true;
        back.exit_time = 1.0f;
        back.duration = 0.25f;
        back.fixed_duration = true;
        s_run.transitions.push_back(back);
        sm.states = {s_idle, s_run};
        // Blend: a 1D blend tree between Idle (Speed 0) and Run (Speed 1).
        anim::State s_blend;
        s_blend.name_hash = h("Blend");
        s_blend.blend_tree_index = {0};
        anim::BlendTree bt;
        anim::BlendNode n0;
        n0.type = anim::kBlend1D;
        n0.param_x = h("Speed");
        n0.children = {1, 2};
        n0.thresholds = {0.0f, 1.0f};
        anim::BlendNode l0, l1;
        l0.clip_index = 0;
        l1.clip_index = 1;
        bt.nodes = {n0, l0, l1};
        s_blend.blend_trees.push_back(bt);
        sm.states.push_back(s_blend);
        d->state_machines.push_back(sm);
        ctrl->data = std::move(d);
    }

    auto* a = new Animator();
    root->add_component(a);
    a->controller = ctrl;
    a->ensure_initialized();

    // 1. The default state, the sprite swap and the event.
    anim::StateInfo info;
    expect(anim::state_info(a, 0, false, &info) && uint32_t(info.short_name_hash) == h("Idle"),
           "the default state is current before the first update");
    step(1, 0.1f);
    expect(sr->sprite == sprite0, "sprite swap: the first sprite at 0.1 s");
    expect(g_events == 0, "no event before its time");
    step(2, 0.1f);  // 0.3 s
    expect(g_events == 1 && g_last_event == "OnStep", "the event fires when time crosses 0.25 s");
    step(3, 0.1f);  // 0.6 s
    expect(sr->sprite == sprite1, "sprite swap: the second sprite after 0.5 s");
    expect(g_events == 1, "the event fires once per crossing");
    step(6, 0.1f);  // 1.2 s: wrapped, the sprite is the first again
    expect(sr->sprite == sprite0, "sprite swap follows the loop");
    expect(g_events == 1, "no event between the loop wrap and 0.25 s");
    step(1, 0.1f);  // 1.3 s
    expect(g_events == 2, "the event fires again on the next loop");
    step(1, 1.0f);  // 2.3 s, one big step over 2.25
    expect(g_events == 3, "a step over a whole loop fires the event exactly once");
    expect(anim::state_info(a, 0, false, &info) && near(info.normalized_time, 2.3f, 1e-3f) && info.loop == 1,
           "normalizedTime runs on across loops");

    // 2. The trigger.
    expect(sr->color.a == 1.0f, "the alpha is its default before Run");
    anim::set_trigger(a, int32_t(h("Go")), true);
    expect(anim::get_bool(a, int32_t(h("Go"))), "SetTrigger sets the trigger");
    step(1, 0.1f);
    expect(anim::state_info(a, 0, false, &info) && uint32_t(info.short_name_hash) == h("Run"),
           "the trigger fires Idle -> Run");
    expect(!anim::get_bool(a, int32_t(h("Go"))), "the transition consumes the trigger");
    expect(near(sr->color.a, 0.5f), "Run's curve drives the alpha");
    step(1, 0.1f);
    expect(anim::state_info(a, 0, false, &info) && uint32_t(info.short_name_hash) == h("Run"),
           "a consumed trigger doesn't fire again");

    // 3. Exit time and a fixed-duration transition, then write defaults.
    step(1, 0.1f);  // Run at normalized 0.4 (0.2 s of 0.5)
    step(1, 0.2f);  // 0.8
    expect(!anim::is_in_transition(a, 0), "no transition before the exit time");
    step(1, 0.15f);  // 1.1: past exit time 1.0
    expect(anim::is_in_transition(a, 0), "the exit time starts Run -> Idle");
    anim::TransitionInfo ti;
    expect(anim::transition_info(a, 0, &ti) && ti.has_fixed_duration && near(ti.duration, 0.25f),
           "the transition reports its fixed duration");
    step(1, 0.1f);
    expect(anim::is_in_transition(a, 0) && sr->color.a > 0.5f && sr->color.a < 1.0f,
           "during the blend the alpha is between Run's and the default");
    step(2, 0.1f);
    expect(!anim::is_in_transition(a, 0) && anim::state_info(a, 0, false, &info) &&
               uint32_t(info.short_name_hash) == h("Idle"),
           "the transition completes after its duration");
    expect(near(sr->color.a, 1.0f), "write defaults: the alpha is back to its default in Idle");

    // 4. Play, CrossFade and a 1D blend tree.
    anim::play(a, int32_t(h("Run")), 0, 0.0f, false);
    expect(anim::state_info(a, 0, false, &info) && uint32_t(info.short_name_hash) == h("Run") && info.normalized_time == 0,
           "Play switches state at once");
    anim::cross_fade(a, int32_t(h("Idle")), 0.2f, 0, 0.0f, 0.0f, true);
    expect(anim::is_in_transition(a, 0), "CrossFadeInFixedTime starts a transition");
    anim::set_float(a, int32_t(h("Speed")), 0.25f);
    anim::play(a, int32_t(h("Blend")), 0, 0.0f, false);
    std::vector<anim::ClipWeight> cw;
    anim::clip_weights(a, 0, false, cw);
    expect(cw.size() == 2 && cw[0].clip == idle && near(cw[0].weight, 0.75f) && cw[1].clip == run &&
               near(cw[1].weight, 0.25f),
           "a 1D blend tree weighs its clips by the parameter");
    step(1, 0.1f);
    expect(near(sr->color.a, 0.75f * 1.0f + 0.25f * 0.5f), "the blend tree's weights blend the alpha");
    expect(!anim::has_state(a, 0, int32_t(h("Nope"))) && anim::has_state(a, 0, int32_t(h("Base Layer.Run"))),
           "HasState by short name and full path");

    // 5. Root motion: a root position curve moving 2 units/s along x.
    GameObject* mover = make_go("mover", nullptr);
    auto move_data = std::make_shared<anim::ClipData>();
    {
        anim::Binding b;
        b.path = 0;
        b.attribute = anim::kTransformPosition;
        b.type_id = 4;
        b.curves = 3;
        b.first_curve = 0;
        move_data->bindings.push_back(b);
        add_streamed_curve(*move_data, {{0.0f, 0.0f}, {1.0f, 2.0f}}, true);
        add_streamed_curve(*move_data, {{0.0f, 0.0f}}, false);
        add_streamed_curve(*move_data, {{0.0f, 0.0f}}, false);
        move_data->has_root_curve = true;
        move_data->root_binding = 0;
    }
    AnimationClip* move = make_clip("Move", 1.0f, true, move_data);
    auto* move_ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
    move_ctrl->clips = {move};
    {
        auto d = std::make_shared<anim::ControllerData>();
        d->layers.push_back(anim::Layer{});
        anim::StateMachine sm;
        sm.states.push_back(state("Move", 0));
        d->state_machines.push_back(sm);
        move_ctrl->data = std::move(d);
    }
    auto* ma = new Animator();
    mover->add_component(ma);
    ma->controller = move_ctrl;
    ma->apply_root_motion = true;
    step(5, 0.1f);
    const Vector3 p = mover->transform()->position();
    expect(near(p.x, 1.0f, 1e-3f) && near(p.y, 0.0f), "applyRootMotion moves the Transform by the curve's delta");
    expect(near(anim::delta_position(ma).x, 0.2f, 1e-3f) && near(anim::velocity(ma).x, 2.0f, 1e-2f),
           "deltaPosition and velocity report the last step's motion");
    step(10, 0.1f);  // across the loop: motion keeps accumulating
    expect(near(mover->transform()->position().x, 3.0f, 1e-2f), "root motion accumulates across loops");

    // 6. Two layers: an override layer at weight 0.5 blends its alpha over the base layer's default, the same every
    //    frame (each layer pass starts from a clean accumulation).
    GameObject* root2 = make_go("root2", nullptr);
    GameObject* body2 = make_go("body", root2->transform());
    auto* sr2 = new render::SpriteRenderer();
    body2->add_component(sr2);
    auto* layered = new RuntimeAnimatorController(ClassID::AnimatorController);
    layered->clips = {idle, run};
    {
        auto d = std::make_shared<anim::ControllerData>();
        anim::Layer base, over;
        base.state_machine = 0;
        over.state_machine = 1;
        over.default_weight = 0.5f;
        d->layers = {base, over};
        anim::StateMachine sm0, sm1;
        sm0.states.push_back(state("Idle", 0));
        sm1.states.push_back(state("Run", 1));
        d->state_machines = {sm0, sm1};
        layered->data = std::move(d);
    }
    auto* a2 = new Animator();
    root2->add_component(a2);
    a2->controller = layered;
    step(1, 0.1f);
    expect(near(sr2->color.a, 0.75f) && sr2->sprite == sprite0, "an override layer at 0.5 blends over the base layer");
    step(3, 0.1f);
    expect(near(sr2->color.a, 0.75f), "layer blending is the same on later frames");
    expect(near(anim::layer_weight(a2, 1), 0.5f) && anim::layer_count(a2) == 2, "layer count and weight");
    anim::set_layer_weight(a2, 1, 1.0f);
    step(1, 0.1f);
    expect(near(sr2->color.a, 0.5f), "SetLayerWeight(1) gives the override layer the whole say");

    delete a2;
    delete layered;
    delete body2;
    delete root2;
    delete ma;
    delete mover;
    delete move_ctrl;
    delete move;
    delete a;
    delete ctrl;
    delete run;
    delete idle;
    delete sprite1;
    delete sprite0;
    delete body;
    delete root;
    flush_graveyard();

    if (g_failures) std::printf("%d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
