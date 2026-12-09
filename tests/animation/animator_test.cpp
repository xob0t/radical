// Headless tests of the Animator (animation/animator.cpp), linked against the whole runtime with no managed runtime
// loaded. Controllers and clips are built in memory in Unity's runtime form (animation/data.h):
// - a trigger fires its transition once and is consumed by it;
// - an exit-time transition with a fixed duration blends back, and write-defaults restores what the old state drove;
// - a sprite swap through pptrCurveMapping follows the clip's time, looping;
// - an AnimationEvent fires exactly once per crossing, across loop wraps and large steps;
// - a 1D blend tree weighs its clips by the parameter;
// - a root position curve becomes motion (deltaPosition, velocity) when applyRootMotion is set;
// - a layer at weight 0 changes nothing; an override controller on the playing controller keeps the state;
// - transition interruption: Any State under interruption source None, ordered "Current State then Next State";
// - a trigger two layers test fires in both; Entry's conditional transitions at start-up;
// - a non-looping state's exit time is reached once; events at a destination's start and in a blend's last step;
// - lifetime: a write that replaces the controller mid-update (as OnEnable may) and a nested Update;
// - Timeline: a director's pose on an Animator without a controller (weights, gaps back to the default, override
//   layers, release), over a controller (which doesn't run meanwhile: no state change, no events), applied at once
//   (Evaluate), a track in a gap leaving the tracks before it, a destroyed director's pose released;
// - Timeline clip timing: extrapolation and its weights, the held last frame, infinite clips, authored mix curves.
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "animation/animation.h"
#include "animation/data.h"
#include "animation/timeline.h"
#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "core/object.h"
#include "physics2d/physics2d.h"
#include "player/player.h"
#include "render/line.h"
#include "render/sprite.h"
#include "render/ui.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"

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
std::map<std::string, int> g_event_counts;
GameObject* g_log_target = nullptr;
std::vector<std::string> g_event_log;
void on_event(GameObject* go, const anim::Event& e) {
    g_events++;
    g_last_event = e.function;
    g_event_counts[e.function]++;
    if (g_log_target && go == g_log_target) g_event_log.push_back(e.function);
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

// A clip that drives nothing, with events (time in seconds, function).
AnimationClip* event_clip(const char* name, float length, bool loop,
                          const std::vector<std::pair<float, const char*>>& events) {
    auto d = std::make_shared<anim::ClipData>();
    for (const auto& ev : events) {
        anim::Event e;
        e.time = ev.first;
        e.function = ev.second;
        e.message_options = 1;
        d->events.push_back(e);
    }
    return make_clip(name, length, loop, d);
}

anim::Parameter param(const char* name, uint32_t type) {
    anim::Parameter p;
    p.hash = h(name);
    p.type = type;
    return p;
}

anim::Condition when(const char* name) { return {anim::kIf, h(name), 0, 0}; }

anim::Transition go_to(uint32_t dest, std::vector<anim::Condition> conds, float duration = 0) {
    anim::Transition t;
    t.destination = dest;
    t.conditions = std::move(conds);
    t.duration = duration;
    t.fixed_duration = true;
    return t;
}

RuntimeAnimatorController* make_ctrl(std::vector<AnimationClip*> clips, std::vector<anim::Parameter> params,
                                     std::vector<anim::StateMachine> machines, std::vector<anim::Layer> layers) {
    auto* c = new RuntimeAnimatorController(ClassID::AnimatorController);
    c->clips = std::move(clips);
    auto d = std::make_shared<anim::ControllerData>();
    d->parameters = std::move(params);
    d->state_machines = std::move(machines);
    d->layers = std::move(layers);
    c->data = std::move(d);
    return c;
}

Animator* make_animator(const char* name, RuntimeAnimatorController* c) {
    GameObject* go = make_go(name, nullptr);
    auto* a = new Animator();
    go->add_component(a);
    a->controller = c;
    a->ensure_initialized();
    return a;
}

uint32_t current_state(Animator* a, int32_t layer = 0) {
    anim::StateInfo info;
    return anim::state_info(a, layer, false, &info) ? uint32_t(info.short_name_hash) : 0;
}

uint32_t next_state(Animator* a, int32_t layer = 0) {
    anim::StateInfo info;
    return anim::state_info(a, layer, true, &info) ? uint32_t(info.short_name_hash) : 0;
}

// A registered float property whose setter plays a script's part: OnEnable replacing the Animator's controller (and
// with it its runtime) or calling Animator.Update in the middle of the Animator's own writes.
float g_probe = 0;
int g_mischief = 0;  // 1: replace the controller; 2: a nested Update, then replace the controller
Animator* g_victim = nullptr;
RuntimeAnimatorController* g_other = nullptr;
float probe_get(Component*) { return g_probe; }
void probe_set(Component*, float v) {
    g_probe = v;
    const int m = g_mischief;
    g_mischief = 0;
    if (m == 2) anim::update_one(g_victim, 0.1f);
    if (m) anim::set_controller(g_victim, g_other);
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

    // 7. A layer at weight 0 changes nothing, even where the base layer (without write defaults) animates nothing.
    {
        GameObject* r = make_go("root7", nullptr);
        GameObject* b = make_go("body", r->transform());
        auto* srz = new render::SpriteRenderer();
        b->add_component(srz);
        anim::State hold = state("Hold", 0);
        hold.write_defaults = false;
        anim::StateMachine sm0, sm1;
        sm0.states = {hold};
        sm1.states = {state("Run", 1)};
        anim::Layer base, over;
        over.state_machine = 1;
        over.default_weight = 0.0f;
        AnimationClip* plain7 = event_clip("Plain7", 1.0f, true, {});
        auto* c = make_ctrl({plain7, run}, {}, {sm0, sm1}, {base, over});
        auto* az = new Animator();
        r->add_component(az);
        az->controller = c;
        step(1, 0.1f);
        srz->color.a = 0.3f;  // a script's value
        step(2, 0.1f);
        expect(near(srz->color.a, 0.3f), "a layer at weight 0 doesn't write the default over the scene's value");
    }

    // 8. An override controller built on the playing controller keeps the state.
    {
        anim::play(a, int32_t(h("Run")), 0, 0.0f, false);
        step(1, 0.1f);
        auto* aoc = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
        aoc->base_controller = ctrl;
        anim::set_controller(a, aoc);
        anim::StateInfo si;
        expect(a->controller == aoc && anim::state_info(a, 0, false, &si) && uint32_t(si.short_name_hash) == h("Run") &&
                   near(si.normalized_time, 0.2f),
               "swapping to an override controller on the same controller keeps the state and its time");
        anim::set_controller(a, ctrl);
        expect(current_state(a) == h("Run"), "and swapping back keeps it too");
    }

    AnimationClip* plain = event_clip("Plain", 1.0f, true, {});

    // 9. Interruption: an Any State transition interrupts a transition whose interruption source is None.
    {
        anim::StateMachine sm;
        sm.states = {state("A", 0), state("B", 0), state("C", 0)};
        sm.states[0].transitions = {go_to(1, {when("ToB")}, 1.0f)};
        anim::Transition any = go_to(2, {when("ToC")});
        any.can_transition_to_self = false;
        sm.any_state = {any};
        auto* c = make_ctrl({plain}, {param("ToB", anim::kParamBool), param("ToC", anim::kParamBool)}, {sm},
                            {anim::Layer{}});
        Animator* x = make_animator("any", c);
        step(1, 0.1f);
        anim::set_bool(x, int32_t(h("ToB")), true);
        step(1, 0.1f);
        expect(anim::is_in_transition(x, 0) && next_state(x) == h("B"), "A -> B starts (interruption source None)");
        anim::set_bool(x, int32_t(h("ToC")), true);
        step(1, 0.1f);
        expect(current_state(x) == h("C") && !anim::is_in_transition(x, 0),
               "an Any State transition interrupts it all the same");
    }

    // 10. Ordered interruption, "Current State then Next State": the search ends at the active transition, so the
    //     source's later transitions and the next state's are not considered; earlier ones are.
    for (int ordered = 1; ordered >= 0; ordered--) {
        anim::StateMachine sm;
        sm.states = {state("A", 0), state("B", 0), state("C", 0), state("D", 0), state("E", 0)};
        anim::Transition active = go_to(1, {when("ToB")}, 1.0f);
        active.interruption = anim::kInterruptSourceThenDestination;
        active.ordered_interruption = ordered != 0;
        sm.states[0].transitions = {go_to(2, {when("X")}), active, go_to(3, {when("Y")})};
        sm.states[1].transitions = {go_to(4, {when("Y")})};
        auto* c = make_ctrl({plain},
                            {param("X", anim::kParamBool), param("ToB", anim::kParamBool), param("Y", anim::kParamBool)},
                            {sm}, {anim::Layer{}});
        Animator* x = make_animator(ordered ? "ordered" : "unordered", c);
        step(1, 0.1f);
        anim::set_bool(x, int32_t(h("ToB")), true);
        step(1, 0.1f);
        anim::set_bool(x, int32_t(h("Y")), true);
        step(1, 0.1f);
        if (ordered) {
            expect(anim::is_in_transition(x, 0) && current_state(x) == h("A") && next_state(x) == h("B"),
                   "ordered: transitions after the active one (the source's and the next state's) don't interrupt");
            anim::set_bool(x, int32_t(h("X")), true);
            step(1, 0.1f);
            expect(current_state(x) == h("C"), "ordered: a transition before the active one interrupts");
        } else {
            expect(current_state(x) == h("D"), "unordered: the source's later transition interrupts first");
        }
    }

    // 11. A trigger two layers test fires in both, then is consumed.
    {
        anim::StateMachine sm;
        sm.states = {state("A", 0), state("B", 0)};
        sm.states[0].transitions = {go_to(1, {when("T")})};
        anim::Layer l0, l1;
        l1.state_machine = 1;
        auto* c = make_ctrl({plain}, {param("T", anim::kParamTrigger)}, {sm, sm}, {l0, l1});
        Animator* x = make_animator("triggers", c);
        step(1, 0.1f);
        anim::set_trigger(x, int32_t(h("T")), true);
        step(1, 0.1f);
        expect(current_state(x, 0) == h("B") && current_state(x, 1) == h("B"), "a shared trigger fires in both layers");
        expect(!anim::get_bool(x, int32_t(h("T"))), "and is consumed after both");
    }

    // 12. Entry: start-up takes Entry's conditional transitions, with the parameters set before the first update.
    {
        anim::StateMachine sm;
        sm.states = {state("A", 0), state("B", 0)};
        sm.default_state = 0;
        anim::Selector entry;
        entry.is_entry = true;
        entry.full_path_hash = h("Base Layer");
        anim::SelectorTransition to_b, to_a;
        to_b.destination = 1;
        to_b.conditions = {when("StartB")};
        to_a.destination = 0;
        entry.transitions = {to_b, to_a};
        sm.selectors = {entry};
        anim::Layer l;
        l.name_hash = h("Base Layer");
        auto* c = make_ctrl({plain}, {param("StartB", anim::kParamBool)}, {sm}, {l});
        Animator* x = make_animator("entryB", c);
        Animator* y = make_animator("entryA", c);
        expect(current_state(x) == h("A"), "before the first update the entry state follows the default parameters");
        anim::set_bool(x, int32_t(h("StartB")), true);
        step(1, 0.1f);
        expect(current_state(x) == h("B"), "Entry's conditional transition picks the start state");
        expect(current_state(y) == h("A"), "without the condition Entry's default transition does");
    }

    // 13. A non-looping state's exit time is reached once: not again at the next "loop" (0.75 -> 1.75).
    {
        AnimationClip* once = event_clip("Once", 1.0f, false, {});
        anim::StateMachine sm;
        sm.states = {state("R", 0), state("S", 0)};
        anim::Transition t = go_to(1, {when("Go")});
        t.has_exit_time = true;
        t.exit_time = 0.75f;
        sm.states[0].transitions = {t};
        auto* c = make_ctrl({once}, {param("Go", anim::kParamBool)}, {sm}, {anim::Layer{}});
        Animator* late = make_animator("exit-late", c);
        Animator* ready = make_animator("exit-ready", c);
        anim::set_bool(ready, int32_t(h("Go")), true);
        step(4, 0.25f);  // past 0.75 with Go false for `late`
        expect(current_state(ready) == h("S"), "the exit time with its condition true fires at 0.75");
        anim::set_bool(late, int32_t(h("Go")), true);
        step(4, 0.25f);  // over 1.75
        expect(current_state(late) == h("R"), "a non-looping state's exit time isn't retried at 1.75");
    }

    // 14. Events at the edges of a transition.
    {
        AnimationClip* src = event_clip("Src", 1.0f, true, {{0.7f, "OnLate"}});
        AnimationClip* hit = event_clip("Hit", 1.0f, false, {{0.0f, "OnHitStart"}});
        AnimationClip* mid = event_clip("Mid", 1.0f, false, {{0.5f, "OnMid"}});
        anim::StateMachine sm;
        sm.states = {state("A", 0), state("B", 1), state("C", 2), state("D", 0)};
        anim::Transition to_c = go_to(2, {when("GoC")}, 0.25f);
        to_c.offset = 0.5f;
        sm.states[0].transitions = {go_to(1, {when("GoB")}, 0.25f), to_c, go_to(3, {when("GoD")}, 0.25f)};
        auto* c = make_ctrl({src, hit, mid},
                            {param("GoB", anim::kParamBool), param("GoC", anim::kParamBool), param("GoD", anim::kParamBool)},
                            {sm}, {anim::Layer{}});
        Animator* xb = make_animator("events-b", c);
        Animator* xc = make_animator("events-c", c);
        Animator* xd = make_animator("events-d", c);
        step(3, 0.125f);  // 0.375
        anim::set_bool(xb, int32_t(h("GoB")), true);
        anim::set_bool(xc, int32_t(h("GoC")), true);
        anim::set_bool(xd, int32_t(h("GoD")), true);
        step(1, 0.125f);  // 0.5: the transitions start, their destinations at weight 0
        expect(g_event_counts["OnHitStart"] == 1, "the destination's event at time 0 fires as the transition starts");
        expect(g_event_counts["OnMid"] == 1, "the destination's event at its start offset fires");
        step(1, 0.125f);  // 0.625, progress 0.5
        expect(g_event_counts["OnLate"] == 0, "no source event before its time");
        step(1, 0.125f);  // 0.75, progress 1: the blend's last step crosses 0.7, then A is left
        expect(!anim::is_in_transition(xd, 0) && current_state(xd) == h("D"), "the transition completes");
        expect(g_event_counts["OnLate"] == 3, "source events crossed in the last blend step fire (once per Animator)");
        step(2, 0.125f);
        expect(g_event_counts["OnHitStart"] == 1 && g_event_counts["OnMid"] == 1 && g_event_counts["OnLate"] == 3,
               "and none fires twice");
    }

    // 15. Lifetime: scripts run by the Animator's own writes replace its controller (and runtime) mid-update.
    anim::register_float_property(212, "m_Probe", probe_get, probe_set);
    {
        auto probe_data = std::make_shared<anim::ClipData>();
        anim::Binding b;
        b.path = h("body");
        b.attribute = h("m_Probe");
        b.type_id = 212;
        probe_data->bindings.push_back(b);
        probe_data->constants = {5.0f};
        AnimationClip* probe = make_clip("Probe", 1.0f, true, probe_data);
        anim::StateMachine sm;
        sm.states = {state("P", 0)};
        auto* c = make_ctrl({probe}, {}, {sm}, {anim::Layer{}});
        anim::StateMachine sm2;
        sm2.states = {state("Q", 0)};
        g_other = make_ctrl({plain}, {}, {sm2}, {anim::Layer{}});

        // On disable, with writeDefaultValuesOnDisable: the default's write swaps the controller.
        GameObject* r = make_go("life", nullptr);
        GameObject* body3 = make_go("body", r->transform());
        body3->add_component(new render::SpriteRenderer());
        auto* x = new Animator();
        r->add_component(x);
        x->controller = c;
        x->write_defaults_on_disable = true;
        step(1, 0.1f);
        expect(near(g_probe, 5.0f), "the probe is animated");
        g_victim = x;
        g_mischief = 1;
        x->enabled = false;
        step(1, 0.1f);
        expect(near(g_probe, 0.0f) && x->controller == g_other && x->runtime && current_state(x) == h("Q"),
               "a controller swapped by the disable's writes keeps its new runtime");

        // During the update: the write runs a nested Update of the same Animator, then swaps its controller.
        g_probe = 0;
        GameObject* r2 = make_go("life2", nullptr);
        GameObject* body4 = make_go("body", r2->transform());
        body4->add_component(new render::SpriteRenderer());
        auto* y = new Animator();
        r2->add_component(y);
        y->controller = c;
        g_victim = y;
        g_mischief = 2;
        step(1, 0.1f);
        // The swap wrote the old controller's defaults back (the probe's 0) before the new controller took over.
        expect(near(g_probe, 0.0f) && y->controller == g_other && current_state(y) == h("Q"),
               "a nested Update is ignored and a mid-update controller swap ends the step cleanly");
        step(2, 0.1f);
        expect(current_state(y) == h("Q"), "the Animator runs on with its new controller");
    }

    // 16. Layers over a base state without write defaults that leaves the property alone: the layers compose over
    //     what the scene holds apart from the Animator, the same every frame (no feedback from their own result).
    {
        auto alpha_clip = [&](const char* name, std::vector<std::pair<float, float>> keys) {
            auto d = std::make_shared<anim::ClipData>();
            anim::Binding b;
            b.path = h("body");
            b.attribute = h("m_Color.a");
            b.type_id = 212;
            d->bindings.push_back(b);
            add_streamed_curve(*d, keys, true);
            return make_clip(name, 1.0f, true, d);
        };
        AnimationClip* half = alpha_clip("Half", {{0.0f, 0.5f}});
        AnimationClip* fade = alpha_clip("Fade", {{0.0f, 0.5f}, {1.0f, 0.0f}});  // 0.5 at its first frame, then less
        // layers: {blending, weight, clip}; base: Hold (no write defaults) or A (writes defaults) -> B (doesn't).
        auto rig = [&](const char* name, int32_t blending, float weight, uint32_t clip, bool blend_base,
                       render::SpriteRenderer** out) {
            anim::State hold = state("Hold", 0);
            hold.write_defaults = false;
            anim::StateMachine sm0, sm1;
            sm0.states = {hold};
            if (blend_base) {
                anim::State wd_on = state("A", 0), wd_off = state("B", 0);
                wd_off.write_defaults = false;
                wd_on.transitions = {go_to(1, {when("Go")}, 1.0f)};
                sm0.states = {wd_on, wd_off};
            }
            sm1.states = {state("L", clip)};
            anim::Layer base, over;
            over.state_machine = 1;
            over.default_weight = weight;
            over.blending = blending;
            auto* c = make_ctrl({plain, half, fade}, {param("Go", anim::kParamBool)}, {sm0, sm1}, {base, over});
            GameObject* r = make_go(name, nullptr);
            GameObject* b = make_go("body", r->transform());
            *out = new render::SpriteRenderer();
            b->add_component(*out);
            auto* x = new Animator();
            r->add_component(x);
            x->controller = c;
            x->ensure_initialized();
            return x;
        };
        render::SpriteRenderer *s_over, *s_add, *s_fade, *s_blend;
        rig("over", anim::kLayerOverride, 0.5f, 1, false, &s_over);
        rig("add", anim::kLayerAdditive, 1.0f, 1, false, &s_add);
        rig("add-fade", anim::kLayerAdditive, 1.0f, 2, false, &s_fade);
        Animator* xb = rig("blend-base", anim::kLayerOverride, 0.5f, 1, true, &s_blend);
        std::string seq_over, seq_add, seq_fade, seq_blend;
        bool over_ok = true, add_ok = true, fade_ok = true, blend_ok = true;
        for (int i = 1; i <= 6; i++) {
            if (i == 2) anim::set_bool(xb, int32_t(h("Go")), true);  // A -> B over 1 s from the second frame
            step(1, 0.1f);
            char buf[64];
            std::snprintf(buf, sizeof buf, " %.4f", s_over->color.a);
            seq_over += buf;
            std::snprintf(buf, sizeof buf, " %.4f", s_add->color.a);
            seq_add += buf;
            std::snprintf(buf, sizeof buf, " %.4f", s_fade->color.a);
            seq_fade += buf;
            std::snprintf(buf, sizeof buf, " %.4f", s_blend->color.a);
            seq_blend += buf;
            over_ok = over_ok && near(s_over->color.a, 0.75f);
            add_ok = add_ok && near(s_add->color.a, 1.0f);
            fade_ok = fade_ok && near(s_fade->color.a, 1.0f - 0.05f * float(i), 2e-3f);
            blend_ok = blend_ok && near(s_blend->color.a, 0.75f);
        }
        std::printf("  alpha per 0.1 s: override w0.5:%s; additive w1 (constant 0.5):%s; additive w1 (0.5 -> 0 over "
                    "1 s):%s; override w0.5 over a WD -> no-WD blend:%s\n",
                    seq_over.c_str(), seq_add.c_str(), seq_fade.c_str(), seq_blend.c_str());
        expect(over_ok, "an override layer at 0.5 over a base without write defaults holds at 0.75");
        expect(add_ok, "an additive layer of a constant clip adds nothing (its first frame is the reference)");
        expect(fade_ok, "an additive layer adds the clip's difference from its first frame, without feedback");
        expect(blend_ok, "a base blend from write defaults to none keeps the layer's result stable");
        s_add->color.a = 0.4f;  // a script's value
        step(1, 0.1f);
        expect(near(s_add->color.a, 0.4f) && near(s_over->color.a, 0.75f),
               "a value a script sets is what the layers then compose over");
    }

    // 17. An exit-time transition starts at its exit time, not at the end of the step that crossed it: with steps
    //     of 0.3 s, A (1 s, exit time 0.5, fixed 0.25 s blend) blends over 0.5 .. 0.75, so A's events at 0.7 fire
    //     and those at 0.76 and 0.8 don't.
    for (int k = 0; k < 2; k++) {
        const float dt = k == 0 ? 0.3f : 1.0f / 60.0f;
        g_event_counts.clear();
        AnimationClip* src = event_clip("Src17", 1.0f, false,
                                        {{0.7f, "OnInBlend"}, {0.76f, "OnJustAfter"}, {0.8f, "OnAfterBlend"}});
        AnimationClip* dst = event_clip("Dst17", 1.0f, true, {{0.05f, "OnDstEarly"}});
        anim::StateMachine sm;
        sm.states = {state("A", 0), state("B", 1)};
        anim::Transition t;
        t.destination = 1;
        t.has_exit_time = true;
        t.exit_time = 0.5f;
        t.duration = 0.25f;
        t.fixed_duration = true;
        sm.states[0].transitions = {t};
        Animator* x = make_animator(k == 0 ? "overshoot" : "overshoot-60", make_ctrl({src, dst}, {}, {sm}, {anim::Layer{}}));
        bool was = false;
        float began = -1, ended = -1, prog = -1, time = 0;
        for (int i = 0; i < 200 && ended < 0; i++) {
            step(1, dt);
            time += dt;
            const bool in = anim::is_in_transition(x, 0);
            if (in && !was) {
                began = time;
                anim::TransitionInfo ti;
                if (anim::transition_info(x, 0, &ti)) prog = ti.normalized_time;
            }
            if (!in && was) ended = time;
            was = in;
        }
        std::printf("  dt %.4f: blend seen from %.4f to %.4f, progress at its first step %.3f; events 0.7=%d 0.76=%d "
                    "0.8=%d dst 0.05=%d\n",
                    dt, began, ended, prog, g_event_counts["OnInBlend"], g_event_counts["OnJustAfter"],
                    g_event_counts["OnAfterBlend"], g_event_counts["OnDstEarly"]);
        expect(g_event_counts["OnInBlend"] == 1 && g_event_counts["OnJustAfter"] == 0 && g_event_counts["OnAfterBlend"] == 0,
               k == 0 ? "dt 0.3: source events fire only up to where the blend ended (0.75)"
                      : "dt 1/60: source events fire only up to where the blend ended (0.75)");
        if (k == 0) {
            expect(near(prog, 0.4f, 1e-3f), "dt 0.3: the step's 0.1 s after the exit time already counts in the blend");
            expect(g_event_counts["OnDstEarly"] == 1, "dt 0.3: the destination plays from the exit time too");
        }
        x->enabled = false;  // its events stay out of the next case's counts
    }

    // Timeline root transform offsets (AnimationOffsetPlayable), from the serialized fields as the director's parser
    // reads them (anim::TrackOffsetSource: m_TrackOffset, m_Position, m_EulerAngles; clip m_Position/m_EulerAngles).
    {
        using anim::TrackOffsetSource;
        Vector3 op{0, 0, 0};
        Quaternion oq{0, 0, 0, 1};
        // Offset modes: ApplyTransformOffsets and Auto without a controller apply; Auto with one and
        // ApplySceneOffsets don't.
        TrackOffsetSource src;
        src.track_offset = 0;
        expect(anim::timeline_root_offset(src, {0, -7.11f, -8}, {0, 0, 0}, op, oq) && near(op.y, -7.11f) && near(op.z, -8),
               "timeline offsets: ApplyTransformOffsets applies the clip's offset");
        src.track_offset = 2;
        expect(anim::timeline_root_offset(src, {1, 0, 0}, {0, 0, 0}, op, oq), "timeline offsets: Auto without a controller applies");
        src.has_controller = true;
        expect(!anim::timeline_root_offset(src, {1, 0, 0}, {0, 0, 0}, op, oq), "timeline offsets: Auto with a controller doesn't");
        src = TrackOffsetSource{};
        src.track_offset = 1;
        expect(!anim::timeline_root_offset(src, {1, 0, 0}, {0, 0, 0}, op, oq), "timeline offsets: ApplySceneOffsets isn't modelled");
        // Euler angles in Unity's order (Z, X, Y): the track's rotation turns the clip's offset, then adds its position.
        src = TrackOffsetSource{};
        src.position = {10, 0, 0};
        src.euler = {0, 0, 90};
        anim::timeline_root_offset(src, {1, 0, 0}, {0, 90, 0}, op, oq);
        const Quaternion want = anim::euler_degrees({0, 0, 90}) * anim::euler_degrees({0, 90, 0});
        expect(near(op.x, 10) && near(op.y, 1) && near(op.z, 0) && near(oq.x, want.x) && near(oq.y, want.y) &&
                   near(oq.z, want.z) && near(oq.w, want.w),
               "timeline offsets: the track's Euler rotation and position compose over the clip's");
        const Quaternion e = anim::euler_degrees({30, 40, 50});
        const Quaternion zxy =
            anim::euler_degrees({0, 40, 0}) * anim::euler_degrees({30, 0, 0}) * anim::euler_degrees({0, 0, 50});
        expect(near(e.x, zxy.x) && near(e.y, zxy.y) && near(e.z, zxy.z) && near(e.w, zxy.w), "Euler order is Z, X, Y");

        // Applied to the root's curves (path ""): a camera path keyed on position only.
        GameObject* cam = make_go("cam", nullptr);
        cam->transform()->local_rotation = anim::euler_degrees({0, 0, 30});  // rest rotation
        auto path_data = std::make_shared<anim::ClipData>();
        {
            anim::Binding b;
            b.path = 0;
            b.attribute = anim::kTransformPosition;
            b.type_id = 4;
            b.curves = 3;
            b.first_curve = 0;
            path_data->bindings.push_back(b);
            add_streamed_curve(*path_data, {{0.0f, 1.0f}, {1.0f, 1.0f}}, true);   // x
            add_streamed_curve(*path_data, {{0.0f, 7.0f}, {1.0f, 12.0f}}, true);  // y
            add_streamed_curve(*path_data, {{0.0f, 0.0f}}, false);                // z
        }
        AnimationClip* path = make_clip("Path", 1.0f, false, path_data);
        auto* ca = new Animator();
        cam->add_component(ca);
        auto* cdir = new PlayableDirector();
        using Layers = std::vector<std::vector<anim::TimelineSample>>;
        auto sample = [&](const TrackOffsetSource& s, const Vector3& clip_pos, const Vector3& clip_euler,
                          bool remove_start, float time) {
            anim::TimelineSample smp{path->instance_id, time, 1.0f};
            smp.root_offset = anim::timeline_root_offset(s, clip_pos, clip_euler, smp.offset_pos, smp.offset_rot);
            smp.remove_start = remove_start;
            return smp;
        };
        TrackOffsetSource none;
        none.track_offset = 1;
        anim::set_timeline_pose(ca, cdir->instance_id, Layers{{sample(none, {0, 0, 0}, {0, 0, 0}, false, 1.0f)}});
        step(1, 0.1f);
        Vector3 p = cam->transform()->local_position;
        expect(near(p.x, 1) && near(p.y, 12) && near(p.z, 0), "timeline: without offsets the root takes the curve's value");
        TrackOffsetSource tr;  // ApplyTransformOffsets, no track transform
        anim::set_timeline_pose(ca, cdir->instance_id, Layers{{sample(tr, {0, -7.11f, -8}, {0, 0, 0}, false, 1.0f)}});
        step(1, 0.1f);
        p = cam->transform()->local_position;
        expect(near(p.x, 1) && near(p.y, 12 - 7.11f) && near(p.z, -8), "timeline: the clip's offset moves the root");
        // removeStartOffset with a track rotated 90 degrees about z; the unkeyed rotation is the offset over the rest.
        tr.position = {0, -5, 0};
        tr.euler = {0, 0, 90};
        for (int pass = 0; pass < 2; pass++) {  // the clip's first pose is cached: the same result again
            anim::set_timeline_pose(ca, cdir->instance_id, Layers{{sample(tr, {0, 0, 0}, {0, 0, 0}, true, 1.0f)}});
            step(1, 0.1f);
        }
        p = cam->transform()->local_position;
        const Quaternion q = cam->transform()->local_rotation;
        const Quaternion want_q = anim::euler_degrees({0, 0, 120});
        // Relative to the first frame (1, 7, 0): (0, 5, 0), turned 90 degrees about z: (-5, 0, 0), then (0, -5, 0).
        expect(near(p.x, -5, 1e-3f) && near(p.y, -5, 1e-3f) && near(p.z, 0, 1e-3f),
               "timeline: removeStartOffset plays from the first frame, turned by the track's Euler rotation");
        expect(std::fabs(q.x * want_q.x + q.y * want_q.y + q.z * want_q.z + q.w * want_q.w) > 0.9999f,
               "timeline: a position-only clip turns the root's rest rotation by the offset (30 + 90 degrees)");
        anim::release_timeline(ca, cdir->instance_id);

        // A rotation-only clip still gets the translation, from the root's rest position.
        GameObject* spinner = make_go("spinner", nullptr);
        spinner->transform()->local_position = {2, 3, 0};
        auto spin_data = std::make_shared<anim::ClipData>();
        {
            anim::Binding b;
            b.path = 0;
            b.attribute = anim::kTransformEuler;
            b.type_id = 4;
            b.curves = 3;
            b.first_curve = 0;
            spin_data->bindings.push_back(b);
            add_streamed_curve(*spin_data, {{0.0f, 0.0f}}, false);
            add_streamed_curve(*spin_data, {{0.0f, 0.0f}}, false);
            add_streamed_curve(*spin_data, {{0.0f, 45.0f}}, false);
        }
        AnimationClip* spin = make_clip("Spin", 1.0f, false, spin_data);
        auto* sa = new Animator();
        spinner->add_component(sa);
        anim::TimelineSample smp{spin->instance_id, 0.5f, 1.0f};
        TrackOffsetSource up;
        up.position = {0, 10, 0};
        smp.root_offset = anim::timeline_root_offset(up, {0, 0, 0}, {0, 0, 0}, smp.offset_pos, smp.offset_rot);
        anim::set_timeline_pose(sa, cdir->instance_id, Layers{{smp}});
        step(1, 0.1f);
        p = spinner->transform()->local_position;
        expect(near(p.x, 2) && near(p.y, 13) && near(p.z, 0), "timeline: a rotation-only clip still gets the translation");
        anim::release_timeline(sa, cdir->instance_id);
        retire_object(cdir);
    }

    // Timeline: AnimationTrack poses (set_timeline_pose), applied in the animation update.
    {
        GameObject* troot = make_go("troot", nullptr);
        GameObject* tbody = make_go("body", troot->transform());
        auto* tsr = new render::SpriteRenderer();
        tbody->add_component(tsr);
        auto fade_data = std::make_shared<anim::ClipData>();
        {
            anim::Binding b;
            b.path = h("body");
            b.attribute = h("m_Color.a");
            b.type_id = 212;
            b.first_curve = 0;
            fade_data->bindings.push_back(b);
            add_streamed_curve(*fade_data, {{0.0f, 0.0f}, {1.0f, 1.0f}}, true);
        }
        AnimationClip* fade = make_clip("Fade", 1.0f, false, fade_data);
        auto* ta = new Animator();
        troot->add_component(ta);
        // A live director: the update releases the pose of one that is gone.
        auto* tdir = new PlayableDirector();
        const int32_t director = tdir->instance_id;
        using Layers = std::vector<std::vector<anim::TimelineSample>>;
        anim::set_timeline_pose(ta, director, Layers{{{fade->instance_id, 0.25f, 1.0f}}});
        step(1, 0.1f);
        expect(near(tsr->color.a, 0.25f), "timeline: the clip's value at its local time, with no controller");
        anim::set_timeline_pose(ta, director, Layers{{{fade->instance_id, 0.5f, 0.5f}}});
        step(1, 0.1f);
        expect(near(tsr->color.a, 0.75f), "timeline: a clip at weight 0.5 blends with the default (1)");
        anim::set_timeline_pose(ta, director, Layers{{}});
        step(1, 0.1f);
        expect(near(tsr->color.a, 1.0f), "timeline: in a gap the property goes back to its default");
        anim::set_timeline_pose(ta, director,
                                Layers{{{fade->instance_id, 0.25f, 1.0f}}, {{fade->instance_id, 0.75f, 0.5f}}});
        step(1, 0.1f);
        expect(near(tsr->color.a, 0.5f), "timeline: an override layer at weight 0.5 over the track (0.25 -> 0.75)");
        step(1, 0.1f);
        expect(near(tsr->color.a, 0.5f), "timeline: the pose stays while the director gives no new one (paused)");
        anim::release_timeline(ta, director + 1);
        expect(ta->timeline != nullptr, "timeline: another director's release leaves the pose alone");
        anim::release_timeline(ta, director);
        expect(near(tsr->color.a, 0.5f) && ta->timeline == nullptr,
               "timeline: release keeps the last pose (Unity's AnimationTracks don't revert)");

        // A track in a gap (an empty layer) leaves what the tracks before it give.
        anim::set_timeline_pose(ta, director, Layers{{{fade->instance_id, 0.25f, 1.0f}}, {}});
        step(1, 0.1f);
        expect(near(tsr->color.a, 0.25f), "timeline: a later track in a gap leaves the earlier track's value");

        // PlayableDirector.Evaluate: the pose is there at once, before any update.
        anim::set_timeline_pose(ta, director, Layers{{{fade->instance_id, 0.6f, 1.0f}}});
        anim::apply_timeline_now(ta);
        expect(near(tsr->color.a, 0.6f), "timeline: apply_timeline_now applies the pose without an update");
        anim::release_timeline(ta, director);

        // Over a controller: the timeline's value wins, and the controller doesn't run meanwhile.
        AnimationClip* tick = event_clip("Tick", 0.2f, true, {{0.1f, "OnTick"}});
        auto* tctrl = make_ctrl({run, tick}, {}, {[] {
                                    anim::StateMachine sm;
                                    sm.states = {state("Run", 0), state("Tick", 1)};
                                    return sm;
                                }()},
                                {anim::Layer{}});
        ta->controller = tctrl;
        ta->ensure_initialized();
        step(1, 0.1f);
        expect(near(tsr->color.a, 0.5f), "timeline: the controller alone drives the property (Run holds 0.5)");
        anim::play(ta, int32_t(h("Tick")), 0, 0.0f, false);
        anim::set_timeline_pose(ta, director, Layers{{{fade->instance_id, 0.1f, 1.0f}}});
        const int ticks = g_event_counts["OnTick"];
        anim::StateInfo before{};
        anim::state_info(ta, 0, false, &before);
        step(5, 0.1f);
        anim::StateInfo during{};
        anim::state_info(ta, 0, false, &during);
        expect(near(tsr->color.a, 0.1f), "timeline: its pose replaces the controller's");
        expect(g_event_counts["OnTick"] == ticks, "timeline: the controller fires no events under a director");
        expect(near(during.normalized_time, before.normalized_time), "timeline: the controller's state doesn't advance");
        anim::release_timeline(ta, director);
        step(3, 0.1f);
        expect(g_event_counts["OnTick"] > ticks, "timeline: after release the controller runs again");

        // A destroyed director lets go at the next update: the property keeps its last value.
        auto* pd = new PlayableDirector();
        const int32_t pd_id = pd->instance_id;
        ta->controller = nullptr;
        ta->ensure_initialized();
        tsr->color.a = 1.0f;
        anim::set_timeline_pose(ta, pd_id, Layers{{{fade->instance_id, 0.3f, 1.0f}}});
        step(1, 0.1f);
        expect(near(tsr->color.a, 0.3f) && ta->timeline != nullptr, "timeline: a live director's pose");
        delete pd;
        step(1, 0.1f);
        expect(near(tsr->color.a, 0.3f) && ta->timeline == nullptr, "timeline: a destroyed director lets go, the pose stays");
        delete ta;
        delete tdir;
        delete tctrl;
        delete tick;
        delete fade;
        delete tsr;
        delete tbody;
        delete troot;
    }

    // Timeline clip timing (anim::timeline_clip_at).
    {
        PlayableDirector::AnimationClipState c;
        c.start = 1.0;
        c.end = 3.0;
        c.pre_mode = 1;  // Hold
        c.post_mode = 0; // None
        c.pre_time = 1.0;
        double local = 0;
        float w = 0;
        expect(anim::timeline_clip_at(c, 2.0, false, local, w) && near(float(local), 1.0f) && near(w, 1.0f),
               "clip timing: inside the clip, local time from its start");
        expect(anim::timeline_clip_at(c, 0.5, false, local, w) && near(float(local), 0.0f),
               "clip timing: Hold before the start gives the first frame");
        expect(!anim::timeline_clip_at(c, 3.0, false, local, w), "clip timing: no post-extrapolation after the end");
        expect(anim::timeline_clip_at(c, 3.0, true, local, w) && near(float(local), 2.0f),
               "clip timing: the director held at the end still shows the clip's last frame");
        c.mix_in = 0.5;
        expect(anim::timeline_clip_at(c, 0.5, false, local, w) && near(w, 0.0f),
               "clip timing: pre-extrapolation weighs as the mix-in curve at the start (0)");
        expect(anim::timeline_clip_at(c, 1.25, false, local, w) && near(w, 0.5f),
               "clip timing: halfway through the default ease-in is 0.5");
        c.post_mode = 1;
        c.post_time = 5.0;
        c.mix_out = 0.5;
        expect(anim::timeline_clip_at(c, 4.0, false, local, w) && near(w, 0.0f) && near(float(local), 2.0f),
               "clip timing: post-extrapolation holds the end, weighed as the mix-out curve at the end (0)");
        // An authored, linear mix-in curve.
        NativeKeyframe keys[2] = {};
        keys[0].time = 0;
        keys[0].value = 0;
        keys[0].out_tangent = 1;
        keys[1].time = 1;
        keys[1].value = 1;
        keys[1].in_tangent = 1;
        NativeAnimationCurve* raw = create_animation_curve(keys, 2);
        c.mix_in_curve = acquire_animation_curve(reinterpret_cast<intptr_t>(raw));
        expect(c.mix_in_curve && anim::timeline_clip_at(c, 1.125, false, local, w) && near(w, 0.25f, 1e-2f),
               "clip timing: an authored mix-in curve is used (linear: 0.25 a quarter in)");
        c.mix_in_curve.reset();
        destroy_animation_curve(reinterpret_cast<intptr_t>(raw));

        PlayableDirector::AnimationClipState inf;
        inf.infinite = true;
        inf.start = 0.5;
        inf.end = 2.5;
        expect(anim::timeline_clip_at(inf, 10.0, false, local, w) && near(float(local), 9.5f) && near(w, 1.0f),
               "clip timing: an infinite clip runs at timeline time past its length");
    }

    delete a2;
    delete layered;
    delete body2;
    delete root2;
    delete ma;
    // Collider2D properties: an attack hitbox sized, moved and made a trigger by a clip (physics2d/animated.cpp). A
    // changed value bumps the collider's shape_version (the next physics sync rebuilds its fixtures); the same value
    // written again doesn't.
    {
        auto d = std::make_shared<anim::ClipData>();
        const char* attrs[] = {"m_Size.x", "m_Offset.y", "m_IsTrigger"};
        for (uint32_t i = 0; i < 3; i++) {
            anim::Binding b;
            b.path = h("hitbox");
            b.attribute = h(attrs[i]);
            b.type_id = 61;  // BoxCollider2D
            b.first_curve = i;
            d->bindings.push_back(b);
        }
        d->constants = {2.5f, 0.75f, 1.0f};
        AnimationClip* swing = make_clip("Swing", 1.0f, true, d);
        anim::StateMachine sm;
        sm.states = {state("Swing", 0)};
        auto* c = make_ctrl({swing}, {}, {sm}, {anim::Layer{}});
        GameObject* r = make_go("attacker", nullptr);
        GameObject* hb = make_go("hitbox", r->transform());
        auto* box = new physics2d::Collider2D(ClassID::BoxCollider2D);
        hb->add_component(box);
        auto* x = new Animator();
        r->add_component(x);
        x->controller = c;
        const uint32_t v0 = box->shape_version;
        step(1, 0.1f);
        expect(near(box->size.x, 2.5f) && near(box->size.y, 1.0f) && near(box->offset.y, 0.75f) && box->is_trigger,
               "a clip drives a BoxCollider2D's size, offset and isTrigger");
        expect(box->shape_version != v0, "the change marks the collider's shape for a rebuild");
        const uint32_t v1 = box->shape_version;
        step(2, 0.1f);
        expect(box->shape_version == v1, "the same values again don't rebuild it");
    }

    delete mover;
    delete move_ctrl;
    // LineRenderer and TrailRenderer properties: the width multiplier, a colour gradient key's channels and the
    // trail's emitting, as Witch's meteorite and Faye's attack clips animate them.
    {
        auto d = std::make_shared<anim::ClipData>();
        auto bind = [&](const char* path, int32_t type, const char* attribute, uint8_t custom) {
            anim::Binding b;
            b.path = h(path);
            b.attribute = h(attribute);
            b.type_id = type;
            b.custom_type = custom;
            b.first_curve = uint32_t(d->bindings.size());
            d->bindings.push_back(b);
        };
        bind("trail", 96, "m_Parameters.widthMultiplier", 30);
        bind("trail", 96, "m_Emitting", 0);
        bind("trail", 96, "m_Time", 0);
        bind("line", 120, "m_Parameters.widthMultiplier", 0);
        bind("line", 120, "m_Parameters.colorGradient.key1.g", 0);
        bind("line", 120, "m_Parameters.colorGradient.key0.a", 0);
        d->constants = {0.25f, 0.0f, 2.0f, 3.0f, 0.5f, 0.75f};
        AnimationClip* clip = make_clip("Meteorite", 1.0f, true, d);
        anim::StateMachine sm;
        sm.states = {state("M", 0)};
        auto* c = make_ctrl({clip}, {}, {sm}, {anim::Layer{}});
        GameObject* r = make_go("meteorite", nullptr);
        auto* trail = new render::TrailRenderer();
        make_go("trail", r->transform())->add_component(trail);
        auto* line = new render::LineRenderer();
        make_go("line", r->transform())->add_component(line);
        auto* x = new Animator();
        r->add_component(x);
        x->controller = c;
        x->ensure_initialized();
        step(1, 0.1f);
        expect(near(trail->width_multiplier, 0.25f) && !trail->emitting && near(trail->time, 2.0f),
               "a TrailRenderer's width multiplier, emitting and time are animated");
        expect(near(line->width_multiplier, 3.0f) && near(line->color_gradient.colors[1].g, 0.5f) &&
                   near(line->color_gradient.alphas[0], 0.75f),
               "a LineRenderer's width multiplier and colour gradient keys are animated");
    }

    // Animated material properties (Kind::Material): Animator writes via edit_property_block(),
    // which must mark has_property_block = true so property_block_if_any() exposes them at draw time.
    {
        auto* mat = new render::Material();
        const int32_t fade_id = render::property_id("_Fade");
        const int32_t color_id = render::property_id("_Color");
        mat->props.set_float(fade_id, 1.0f);
        const float init_col[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        mat->props.set_vector(color_id, init_col);

        auto d = std::make_shared<anim::ClipData>();
        // Float property: top nibble >= 8 (s.comp = -1); vector alpha channel: top nibble 3 (s.comp = 3).
        anim::Binding b_fade;
        b_fade.path = h("fx");
        b_fade.attribute = (8u << 28) | (h("_Fade") & 0x0fffffffu);
        b_fade.type_id = int32_t(ClassID::SpriteRenderer);
        b_fade.custom_type = anim::kCustomRendererMaterial;
        b_fade.first_curve = 0;
        anim::Binding b_alpha;
        b_alpha.path = h("fx");
        b_alpha.attribute = (3u << 28) | (h("_Color") & 0x0fffffffu);
        b_alpha.type_id = int32_t(ClassID::SpriteRenderer);
        b_alpha.custom_type = anim::kCustomRendererMaterial;
        b_alpha.first_curve = 1;
        d->bindings = {b_fade, b_alpha};
        d->constants = {0.35f, 0.25f};

        AnimationClip* clip = make_clip("MatFade", 1.0f, true, d);
        anim::StateMachine sm;
        sm.states = {state("Fade", 0)};
        auto* c = make_ctrl({clip}, {}, {sm}, {anim::Layer{}});
        GameObject* r = make_go("matroot", nullptr);
        auto* sr = new render::SpriteRenderer();
        sr->push_shared_material(mat);
        make_go("fx", r->transform())->add_component(sr);
        auto* x = new Animator();
        r->add_component(x);
        x->controller = c;
        x->ensure_initialized();
        expect(!sr->has_property_block && sr->property_block_if_any() == nullptr,
               "renderer starts without a MaterialPropertyBlock before animation writes");
        step(1, 0.1f);
        const render::PropertySheet* pb = sr->property_block_if_any();
        const render::PropValue* pv_fade = pb ? pb->find(fade_id) : nullptr;
        const render::PropValue* pv_color = pb ? pb->find(color_id) : nullptr;
        expect(sr->has_property_block && pb != nullptr,
               "animated material curve marks has_property_block and exposes property_block_if_any() for draw");
        expect(pv_fade && near(pv_fade->as_float(), 0.35f) && pv_color && near(pv_color->vec_component(3), 0.25f) &&
                   near(pv_color->vec_component(0), 1.0f),
               "animated float and color-channel material overrides reach the draw property block");
    }

    // ClipData::sample() fast paths: exact parity with sample_curve() across streamed, dense, and constant curves,
    // including dense boundary clamping, dense_frames == 0, and lock-free resolve_pptr().
    {
        anim::ClipData d;
        add_streamed_curve(d, {{0.0f, 1.0f}, {0.5f, 3.0f}, {1.0f, -2.0f}}, true);
        add_streamed_curve(d, {{0.0f, 10.0f}, {0.25f, 20.0f}}, false);
        d.dense_count = 3;
        d.dense_frames = 3;
        d.dense_begin = 0.2f;
        d.dense_rate = 2.0f;  // frames at t = 0.2, 0.7, 1.2
        d.dense = {
            1.0f, 2.0f, 3.0f,
            4.0f, 6.0f, 9.0f,
            10.0f, 12.0f, 15.0f,
        };
        d.constants = {7.5f, -0.25f};
        std::vector<float> buf(d.curve_count(), 0.0f);
        bool all_match = true;
        for (float t : {-1.0f, 0.0f, 0.2f, 0.45f, 0.7f, 0.95f, 1.2f, 2.0f}) {
            d.sample(t, buf.data());
            for (uint32_t i = 0; i < d.curve_count(); i++) {
                if (!near(buf[i], d.sample_curve(i, t), 1e-6f)) all_match = false;
            }
        }
        expect(all_match, "ClipData::sample matches sample_curve across streamed, dense, and constant curves");

        // dense_frames == 0 fills dense outputs with zero without reading out of bounds.
        anim::ClipData empty_dense;
        empty_dense.dense_count = 2;
        empty_dense.dense_frames = 0;
        empty_dense.constants = {42.0f};
        float out[3] = {9.0f, 9.0f, 9.0f};
        empty_dense.sample(0.5f, out);
        expect(out[0] == 0.0f && out[1] == 0.0f && out[2] == 42.0f,
               "ClipData::sample handles dense_frames == 0 alongside constants");

        // resolve_pptr lock-free fast path returns live objects and null for out-of-range/destroyed entries.
        auto* sp_live = new render::Sprite();
        auto* sp_dead = new render::Sprite();
        d.pptrs.resize(3);
        d.pptr_ids = {sp_live->instance_id, sp_dead->instance_id, 0};
        d.pptr_resolved = {1, 1, 1};
        expect(d.resolve_pptr(0) == sp_live && d.resolve_pptr(2) == nullptr && d.resolve_pptr(-1) == nullptr &&
                   d.resolve_pptr(3) == nullptr,
               "ClipData::resolve_pptr lock-free fast path returns live object and nulls");
        retire_object(sp_dead);
        expect(d.resolve_pptr(1) == nullptr, "ClipData::resolve_pptr returns null after target retirement");
        delete sp_live;
    }

    // Motion.isLooping: the clip's Loop Time.
    {
        auto is_looping = reinterpret_cast<bool (*)(intptr_t)>(
            icalls::registered_for_test("UnityEngine.Motion::get_isLooping_Injected(System.IntPtr)"));
        expect(is_looping != nullptr, "Motion.isLooping is registered");
        if (is_looping) {
            AnimationClip* looping = make_clip("Loops", 1.0f, true, std::make_shared<anim::ClipData>());
            AnimationClip* once = make_clip("Once", 1.0f, false, std::make_shared<anim::ClipData>());
            expect(is_looping(reinterpret_cast<intptr_t>(looping)) && !is_looping(reinterpret_cast<intptr_t>(once)),
                   "Motion.isLooping is the clip's Loop Time");
        }
    }

    // Pooled EvalScratch re-entrancy: an AnimationEvent firing on Animator A may step Animator B
    // via anim::update_one() without clobbering A's pending events or B's pose.
    {
        static Animator* nested_target = nullptr;
        static int nested_after = 0;
        auto* go_a = new GameObject();
        auto* tr_a = new Transform();
        go_a->add_component(tr_a);
        auto* anim_a = new Animator();
        go_a->add_component(anim_a);

        auto* go_b = new GameObject();
        auto* tr_b = new Transform();
        go_b->add_component(tr_b);
        auto* anim_b = new Animator();
        go_b->add_component(anim_b);
        nested_target = anim_b;

        auto d_a = std::make_shared<anim::ClipData>();
        add_streamed_curve(*d_a, {{0.0f, 0.0f}, {1.0f, 10.0f}}, true);
        add_streamed_curve(*d_a, {{0.0f, 0.0f}, {1.0f, 0.0f}}, true);
        add_streamed_curve(*d_a, {{0.0f, 0.0f}, {1.0f, 0.0f}}, true);
        {
            anim::Binding b;
            b.path = 0;
            b.attribute = anim::kTransformPosition;
            b.type_id = 4;
            b.first_curve = 0;
            d_a->bindings.push_back(b);
            anim::Event e1;
            e1.time = 0.2f;
            e1.function = "step_other";
            e1.message_options = 1;
            d_a->events.push_back(e1);
            anim::Event e2;
            e2.time = 0.4f;
            e2.function = "after_nested";
            e2.message_options = 1;
            d_a->events.push_back(e2);
        }
        AnimationClip* clip_a = make_clip("NestedA", 1.0f, false, d_a);

        auto d_b = std::make_shared<anim::ClipData>();
        add_streamed_curve(*d_b, {{0.0f, 0.0f}, {1.0f, 20.0f}}, true);
        add_streamed_curve(*d_b, {{0.0f, 0.0f}, {1.0f, 0.0f}}, true);
        add_streamed_curve(*d_b, {{0.0f, 0.0f}, {1.0f, 0.0f}}, true);
        {
            anim::Binding b;
            b.path = 0;
            b.attribute = anim::kTransformPosition;
            b.type_id = 4;
            b.first_curve = 0;
            d_b->bindings.push_back(b);
        }
        AnimationClip* clip_b = make_clip("NestedB", 1.0f, false, d_b);

        auto make_single_ctrl = [](AnimationClip* clip) {
            anim::StateMachine sm;
            sm.states.push_back(state("Play", 0));
            anim::Layer layer;
            layer.state_machine = 0;
            layer.default_weight = 1.0f;
            return make_ctrl({clip}, {}, {std::move(sm)}, {std::move(layer)});
        };
        RuntimeAnimatorController* ctrl_a = make_single_ctrl(clip_a);
        RuntimeAnimatorController* ctrl_b = make_single_ctrl(clip_b);
        anim_a->controller = ctrl_a;
        anim_b->controller = ctrl_b;

        nested_after = 0;
        anim::set_event_observer_for_test([](GameObject*, const anim::Event& e) {
            if (e.function == "step_other" && nested_target) anim::update_one(nested_target, 0.5f);
            if (e.function == "after_nested") nested_after++;
        });
        anim::update_one(anim_a, 0.5f);
        anim::set_event_observer_for_test(on_event);
        expect(near(tr_a->local_position.x, 5.0f) && near(tr_b->local_position.x, 10.0f) && nested_after == 1,
               "pooled EvalScratch supports re-entrant Animator evaluation from an AnimationEvent");

        nested_target = nullptr;
        delete ctrl_b;
        delete ctrl_a;
        delete clip_b;
        delete clip_a;
        delete anim_b;
        delete tr_b;
        delete go_b;
        delete anim_a;
        delete tr_a;
        delete go_a;
    }

    // Active-Animator index: tracks hierarchy activity, Behaviour.enabled, note_inactive timing,
    // mid-pass same-frame activation in creation order, and detached destruction.
    {
        const size_t base_idx = anim::active_animator_index_size();
        GameObject* parent = make_go("idx_parent", nullptr);
        parent->set_active_self(false);

        auto pos_clip = [&](const char* cname, float xval) {
            auto d = std::make_shared<anim::ClipData>();
            anim::Binding b;
            b.path = 0;
            b.attribute = 1;  // Transform.localPosition (3 floats)
            b.type_id = int32_t(ClassID::Transform);
            b.first_curve = 0;
            d->bindings = {b};
            d->constants = {xval, 0.0f, 0.0f};
            return make_clip(cname, 1.0f, true, d);
        };
        auto act_clip = [&](const char* cname, const char* target_path) {
            auto d = std::make_shared<anim::ClipData>();
            anim::Binding b;
            b.path = h(target_path);
            b.attribute = h("m_IsActive");
            b.type_id = int32_t(ClassID::GameObject);
            b.first_curve = 0;
            d->bindings = {b};
            d->constants = {1.0f};
            return make_clip(cname, 1.0f, true, d);
        };
        auto simple_ctrl = [&](AnimationClip* cl) {
            anim::StateMachine sm;
            sm.states = {state("S", 0)};
            return make_ctrl({cl}, {}, {sm}, {anim::Layer{}});
        };

        // 1. Inactive subtree stays out of the active index.
        GameObject* child = make_go("idx_child", parent->transform());
        auto* ca = new Animator();
        AnimationClip* c_clip = pos_clip("ChildX", 7.0f);
        auto* c_ctrl = simple_ctrl(c_clip);
        ca->controller = c_ctrl;
        ca->write_defaults_on_disable = true;
        child->add_component(ca);
        expect(anim::active_animator_index_size() == base_idx,
               "active index: inactive subtree Animator stays out of index");

        // 2. Activating parent inserts child; running sets default (0) -> 7.
        parent->set_active_self(true);
        expect(anim::active_animator_index_size() == base_idx + 1,
               "active index: activating parent inserts child Animator");
        step(1, 0.1f);
        expect(near(child->transform()->local_position.x, 7.0f),
               "active index: activated child Animator evaluates");

        // 3. Disabling keeps it indexed until update() runs note_inactive (writing default 0), then drops it.
        player::set_behaviour_enabled(ca, false);
        expect(anim::active_animator_index_size() == base_idx + 1,
               "active index: disabled previously-active Animator stays queued for note_inactive");
        step(1, 0.1f);
        expect(near(child->transform()->local_position.x, 0.0f) &&
                   anim::active_animator_index_size() == base_idx,
               "active index: update() runs write_defaults_on_disable and removes disabled Animator");

        // 4. Re-enabling via set_behaviour_enabled re-inserts and evaluates.
        player::set_behaviour_enabled(ca, true);
        expect(anim::active_animator_index_size() == base_idx + 1,
               "active index: re-enabling Animator re-inserts into index");
        step(1, 0.1f);
        expect(near(child->transform()->local_position.x, 7.0f),
               "active index: re-enabled Animator evaluates again");

        // 5. Mid-pass activation: earlier Animator activating a later-creation inactive GameObject
        //    evaluates the later Animator on the SAME frame (matching full-table creation order),
        //    while an earlier-creation inactive GameObject waits for the next frame.
        GameObject* mid_root = make_go("mid_root", nullptr);
        GameObject* early_go = make_go("early_go", mid_root->transform());
        early_go->set_active_self(false);
        auto* early_a = new Animator();
        AnimationClip* early_clip = pos_clip("EarlyX", 11.0f);
        auto* early_ctrl = simple_ctrl(early_clip);
        early_a->controller = early_ctrl;
        early_go->add_component(early_a);

        auto* driver_a = new Animator();
        AnimationClip* drv_late_clip = act_clip("ActivateLate", "late_go");
        auto* drv_late_ctrl = simple_ctrl(drv_late_clip);
        driver_a->controller = drv_late_ctrl;
        mid_root->add_component(driver_a);

        GameObject* late_go = make_go("late_go", mid_root->transform());
        late_go->set_active_self(false);
        auto* late_a = new Animator();
        AnimationClip* late_clip = pos_clip("LateX", 19.0f);
        auto* late_ctrl = simple_ctrl(late_clip);
        late_a->controller = late_ctrl;
        late_go->add_component(late_a);

        step(1, 0.1f);
        expect(late_go->active_in_hierarchy() && near(late_go->transform()->local_position.x, 19.0f),
               "active index: later-creation Animator activated mid-pass runs on the same frame");

        // Activate earlier-creation inactive Animator mid-pass -> must wait for the NEXT frame.
        AnimationClip* drv_early_clip = act_clip("ActivateEarly", "early_go");
        auto* drv_early_ctrl = simple_ctrl(drv_early_clip);
        anim::set_controller(driver_a, drv_early_ctrl);
        step(1, 0.1f);
        expect(early_go->active_in_hierarchy() && near(early_go->transform()->local_position.x, 0.0f),
               "active index: earlier-creation Animator activated mid-pass waits for next frame");
        step(1, 0.1f);
        expect(near(early_go->transform()->local_position.x, 11.0f),
               "active index: earlier-creation Animator evaluates on the following frame");

        // 6. Retiring a detached Animator that still had was_active=true cleans up its index slot.
        retire_object(parent);  // unlinks child? parent unlink only affects parent's components
        retire_object(child);   // unlinks ca while ca->runtime->was_active == true
        retire_object(ca);
        retire_object(late_a);
        retire_object(driver_a);
        retire_object(early_a);
        retire_object(late_go);
        retire_object(early_go);
        retire_object(mid_root);
        flush_graveyard();
        expect(anim::active_animator_index_size() == base_idx,
               "active index: retiring active/detached Animators leaves index count unchanged");

        // 7. Prefab-asset (persistent_asset) Animator stepped via update_one never enters the active index
        // and never gets note_inactive defaults written onto the asset during anim::update().
        {
            GameObject* prefab_go = make_go("prefab_anim_go", nullptr);
            prefab_go->persistent_asset = true;
            auto* prefab_a = new Animator();
            prefab_a->persistent_asset = true;
            prefab_a->controller = c_ctrl;
            prefab_a->write_defaults_on_disable = true;
            prefab_go->add_component(prefab_a);
            anim::update_one(prefab_a, 0.1f);
            expect(anim::active_animator_index_size() == base_idx,
                   "active index: persistent_asset Animator stepped via update_one stays out of active index");
            prefab_go->set_active_self(false);
            step(1, 0.1f);
            expect(near(prefab_go->transform()->local_position.x, 7.0f),
                   "active index: persistent_asset Animator does not get note_inactive write-defaults");
            retire_object(prefab_a);
            retire_object(prefab_go);
            flush_graveyard();
        }

        // 8. Bulk deactivation stress test: SetActive(false) on a root holding N running Animators
        // must drain note_inactive in O(N) without quadratic re-copy/re-sort per Animator.
        for (int bulk_n : {500, 1000, 2000}) {
            GameObject* bulk_root = make_go("bulk_root", nullptr);
            std::vector<GameObject*> bulk_gos;
            std::vector<Animator*> bulk_anims;
            bulk_gos.reserve(size_t(bulk_n));
            bulk_anims.reserve(size_t(bulk_n));
            for (int i = 0; i < bulk_n; ++i) {
                GameObject* g = make_go("bulk_child", bulk_root->transform());
                auto* ba = new Animator();
                ba->controller = c_ctrl;
                ba->write_defaults_on_disable = true;
                g->add_component(ba);
                bulk_gos.push_back(g);
                bulk_anims.push_back(ba);
            }
            step(1, 0.1f);  // mark all N running (was_active = true)
            expect(anim::active_animator_index_size() == base_idx + size_t(bulk_n),
                   "bulk deactivation: all running Animators indexed");

            bulk_root->set_active_self(false);
            const auto t0 = std::chrono::steady_clock::now();
            step(1, 0.1f);
            const auto t1 = std::chrono::steady_clock::now();
            const double bulk_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            std::printf("bulk deactivation stress (N=%d): %.3f ms\n", bulk_n, bulk_ms);
            expect(anim::active_animator_index_size() == base_idx,
                   "bulk deactivation: all Animators evicted after single note_inactive pass");
            expect(near(bulk_gos.front()->transform()->local_position.x, 0.0f) &&
                       near(bulk_gos.back()->transform()->local_position.x, 0.0f),
                   "bulk deactivation: write_defaults_on_disable restored defaults across bulk subtree");
            // Quadratic regression was ~20 ms on PC for N=2000; linear pass stays well under 10 ms.
            expect(bulk_ms < 10.0, "bulk deactivation: drain stays O(N) (< 10 ms)");

            for (Animator* ba : bulk_anims) retire_object(ba);
            for (GameObject* g : bulk_gos) retire_object(g);
            retire_object(bulk_root);
            flush_graveyard();
            expect(anim::active_animator_index_size() == base_idx,
                   "bulk deactivation: cleanup leaves active index unchanged");
        }

        delete drv_early_ctrl;
        delete drv_early_clip;
        delete late_ctrl;
        delete late_clip;
        delete drv_late_ctrl;
        delete drv_late_clip;
        delete early_ctrl;
        delete early_clip;
        delete c_ctrl;
        delete c_clip;
    }

    // 18. Non-looping exitTime >= 1.0 with conditions and negative-speed reverse playback (e.g. a Default -> Enable
    //     -> Disable -> Enable toggle whose Disable state plays the same clip at speed -1 with cycleOffset 1 and both
    //     Enable <-> Disable transitions require hasExitTime = true, exitTime = 1.0).
    {
        auto fade_data = std::make_shared<anim::ClipData>();
        {
            anim::Binding b;
            b.path = h("body");
            b.attribute = h("m_Color.a");
            b.type_id = 212;
            fade_data->bindings.push_back(b);
            add_streamed_curve(*fade_data, {{0.0f, 0.0f}, {0.2f, 1.0f}}, true);
        }
        AnimationClip* fade = make_clip("FadeIn", 0.2f, false, fade_data);

        anim::State s_def = state("Default", 0);
        s_def.speed = 0.0f;
        s_def.transitions = {go_to(2, {when("Enable")})};

        anim::State s_dis = state("Disable", 0);
        s_dis.speed = -1.0f;
        s_dis.cycle_offset = 1.0f;
        anim::Transition dis_to_en = go_to(2, {when("Enable")});
        dis_to_en.has_exit_time = true;
        dis_to_en.exit_time = 1.0f;
        s_dis.transitions = {dis_to_en};

        anim::State s_en = state("Enable", 0);
        s_en.speed = 1.0f;
        anim::Transition en_to_dis = go_to(1, {{anim::kIfNot, h("Enable"), 0, 0}});
        en_to_dis.has_exit_time = true;
        en_to_dis.exit_time = 1.0f;
        s_en.transitions = {en_to_dis};

        anim::State s_off = state("FromOffset", 0);
        s_off.speed = 0.0f;
        anim::Transition off_to_dis = go_to(1, {when("JumpOffset")});
        off_to_dis.offset = 0.25f;
        s_off.transitions = {off_to_dis};

        anim::StateMachine sm;
        sm.states = {s_def, s_dis, s_en, s_off};
        RuntimeAnimatorController* toggle_ctrl =
            make_ctrl({fade}, {param("Enable", anim::kParamBool), param("JumpOffset", anim::kParamBool)}, {sm},
                      {anim::Layer{}});

        GameObject* tr = make_go("toggle-root", nullptr);
        GameObject* tb = make_go("body", tr->transform());
        auto* tsr = new render::SpriteRenderer();
        tb->add_component(tsr);
        auto* ta = new Animator();
        ta->controller = toggle_ctrl;
        ta->keep_state_on_disable = true;
        tr->add_component(ta);
        ta->ensure_initialized();

        // Default holds alpha at 0.
        step(1, 0.05f);
        expect(current_state(ta) == h("Default") && near(tsr->color.a, 0.0f),
               "toggle: Default state holds alpha at 0");

        // Enable = true -> enters Enable; flipping Enable = false mid-clip waits until exitTime 1.0.
        anim::set_bool(ta, int32_t(h("Enable")), true);
        step(1, 0.05f);  // transition Default -> Enable (offset 0)
        expect(current_state(ta) == h("Enable"), "toggle: Enable=true transitions Default -> Enable");
        step(2, 0.05f);  // nt = 0.5
        expect(near(tsr->color.a, 0.5f), "toggle: Enable fades alpha to 0.5 at mid-clip");
        anim::set_bool(ta, int32_t(h("Enable")), false);
        step(1, 0.05f);  // nt = 0.75 < 1.0: must not leave yet
        expect(current_state(ta) == h("Enable"), "toggle: exitTime 1.0 holds Enable until clip completes");
        anim::set_bool(ta, int32_t(h("Enable")), true);
        step(3, 0.05f);  // nt = 1.50 > 1.0 with Enable still true
        expect(current_state(ta) == h("Enable") && near(tsr->color.a, 1.0f),
               "toggle: Enable stays at alpha 1.0 past normalizedTime 1.0 while Enable is true");

        // Sleep and wake with keepStateOnDisable, then set Enable = false long after nt > 1.0.
        ta->enabled = false;
        anim::behaviour_enabled_changed(ta);
        step(2, 0.05f);
        ta->enabled = true;
        anim::behaviour_enabled_changed(ta);
        anim::set_bool(ta, int32_t(h("Enable")), false);
        step(1, 0.05f);  // Enable -> Disable fires even though prev > 1.0
        expect(current_state(ta) == h("Disable"),
               "toggle: Enable -> Disable with exitTime 1.0 fires when condition flips after normalizedTime > 1.0");
        step(2, 0.05f);  // Disable plays backwards from cycleOffset 1.0 -> clip_nt = 0.5
        expect(near(tsr->color.a, 0.5f), "toggle: negative-speed Disable fades alpha backwards to 0.5");
        step(3, 0.05f);  // nt = 1.25 >= 1.0, clip_nt = -0.25 -> clamped to 0.0
        anim::StateInfo dinfo;
        expect(anim::state_info(ta, 0, false, &dinfo) && dinfo.normalized_time >= 1.0f && near(tsr->color.a, 0.0f),
               "toggle: negative-speed Disable reports normalizedTime >= 1.0 and clamps alpha to 0.0");

        // Enable flips back to true after Disable finished -> Disable -> Enable fires via exitTime 1.0.
        anim::set_bool(ta, int32_t(h("Enable")), true);
        step(1, 0.05f);
        expect(current_state(ta) == h("Enable"),
               "toggle: Disable -> Enable with exitTime 1.0 fires after negative-speed Disable settles");
        step(4, 0.05f);
        expect(near(tsr->color.a, 1.0f), "toggle: re-entering Enable fades alpha back to 1.0");

        // Reverse entry offsets (cycleOffset 1, speed -1): entering at normalized offset 0.25 via controller transition,
        // Play and CrossFade all map to clip 1.0 - 0.25 = 0.75 (not clamped 1.25 -> 1.0).
        anim::play(ta, int32_t(h("FromOffset")), 0, 0.0f, false);
        step(1, 0.0f);
        anim::set_bool(ta, int32_t(h("JumpOffset")), true);
        step(1, 0.0f);
        expect(current_state(ta) == h("Disable") && near(tsr->color.a, 0.75f),
               "reverse offset: controller transition with offset 0.25 samples clip 0.75");
        step(1, 0.05f);  // 0.25 -> 0.50 in state, 0.75 -> 0.50 in clip
        expect(near(tsr->color.a, 0.5f), "reverse offset: stepping after transition offset advances backwards to 0.5");

        anim::play(ta, int32_t(h("Disable")), 0, 0.25f, false);
        step(1, 0.0f);
        expect(near(tsr->color.a, 0.75f), "reverse offset: Play(Disable, 0, 0.25) samples clip 0.75");
        step(1, 0.05f);
        expect(near(tsr->color.a, 0.5f), "reverse offset: stepping after Play(0.25) advances backwards to 0.5");

        // CrossFade (normalized offset 0.25) and CrossFadeInFixedTime (fixed offset 0.05 s = 0.25 of 0.2 s clip).
        anim::set_bool(ta, int32_t(h("Enable")), false);
        anim::play(ta, int32_t(h("Default")), 0, 0.0f, false);  // alpha = 0.0
        step(1, 0.0f);
        anim::cross_fade(ta, int32_t(h("Disable")), 1.0f, 0, 0.25f, 0.5f, false);
        step(1, 0.0f);  // 50/50 blend between Default (0.0) and Disable at normalized offset 0.25 (clip 0.75) -> 0.375
        expect(anim::is_in_transition(ta, 0) && near(tsr->color.a, 0.375f),
               "reverse offset: CrossFade(Disable, normalized offset 0.25) samples clip 0.75");

        anim::play(ta, int32_t(h("Default")), 0, 0.0f, false);  // alpha = 0.0
        step(1, 0.0f);
        anim::cross_fade(ta, int32_t(h("Disable")), 0.2f, 0, 0.05f, 0.5f, true);
        step(1, 0.0f);  // 50/50 blend between Default (0.0) and Disable at fixed offset 0.05 s (clip 0.75) -> 0.375
        expect(anim::is_in_transition(ta, 0) && near(tsr->color.a, 0.375f),
               "reverse offset: CrossFadeInFixedTime(Disable, 0.05 s) samples clip 0.75");
        step(2, 0.05f);  // blend completes (0.1 s remaining); Disable advanced 0.25 -> 0.75 (clip 0.25)
        expect(!anim::is_in_transition(ta, 0) && current_state(ta) == h("Disable") && near(tsr->color.a, 0.25f),
               "reverse offset: CrossFadeInFixedTime(Disable, 0.05 s) completes at clip 0.25");

        retire_object(ta);
        retire_object(tsr);
        retire_object(tb);
        retire_object(tr);
        flush_graveyard();
        delete toggle_ctrl;
        delete fade;
    }

    // 19. Any State -> B with exitTime >= 1, a held bool, a nonzero blend and canTransitionToSelf: the already-active
    //     Any State transition must not restart itself every frame once past the exit time.
    for (int sub = 0; sub < 2; sub++) {
        AnimationClip* ca = event_clip("AnyA", 1.0f, false, {});
        AnimationClip* cb = event_clip("AnyB", 1.0f, false, {});
        anim::StateMachine sm;
        sm.states = {state("A", 0), state("B", 1)};
        anim::Transition any = go_to(1, {when("Go")}, 0.4f);
        any.has_exit_time = true;
        any.exit_time = 1.0f;
        any.fixed_duration = true;
        any.can_transition_to_self = true;
        sm.any_state = {any};
        RuntimeAnimatorController* ctrl19 = make_ctrl({ca, cb}, {param("Go", anim::kParamBool)}, {sm}, {anim::Layer{}});
        Animator* x = make_animator(sub == 0 ? "any-late" : "any-cross", ctrl19);
        if (sub == 0) {
            step(6, 0.2f);  // A at nt = 1.2 with Go false
            anim::set_bool(x, int32_t(h("Go")), true);
            step(1, 0.1f);  // starts blend at progress 0
        } else {
            anim::set_bool(x, int32_t(h("Go")), true);
            step(4, 0.2f);  // A at 0.8
            step(1, 0.3f);  // crosses 1.0 -> 1.1, rest = 1/3 -> elapsed 0.1 / 0.4 = 0.25
        }
        expect(anim::is_in_transition(x, 0) && next_state(x) == h("B"),
               sub == 0 ? "any-state exitTime >= 1 (late bool): blend starts"
                        : "any-state exitTime >= 1 (crossing): blend starts");
        anim::TransitionInfo ti0{}, ti1{};
        anim::transition_info(x, 0, &ti0);
        step(1, 0.1f);  // must advance, not reset to 0
        anim::transition_info(x, 0, &ti1);
        expect(anim::is_in_transition(x, 0) && ti1.normalized_time > ti0.normalized_time + 0.1f,
               sub == 0 ? "any-state exitTime >= 1 (late bool): blend advances without restarting"
                        : "any-state exitTime >= 1 (crossing): blend advances without restarting");
        step(4, 0.1f);  // blend finishes
        expect(!anim::is_in_transition(x, 0) && current_state(x) == h("B"),
               sub == 0 ? "any-state exitTime >= 1 (late bool): blend completes with bool held true"
                        : "any-state exitTime >= 1 (crossing): blend completes with bool held true");
        x->enabled = false;
        anim::behaviour_enabled_changed(x);
    }

    // 20. Persistent exitTime >= 1 eligibility applies only to non-looping states; looping states keep single-crossing
    //     semantics for e >= 1 (both e = 1.0 and e = 2.5).
    for (int loop_clip = 0; loop_clip < 2; loop_clip++) {
        for (float exit_t : {1.0f, 2.5f}) {
            AnimationClip* clip20 = event_clip("Clip20", 1.0f, loop_clip != 0, {});
            anim::StateMachine sm;
            sm.states = {state("Src", 0), state("Dst", 0)};
            anim::Transition t = go_to(1, {when("Go")});
            t.has_exit_time = true;
            t.exit_time = exit_t;
            sm.states[0].transitions = {t};
            RuntimeAnimatorController* ctrl20 =
                make_ctrl({clip20}, {param("Go", anim::kParamBool)}, {sm}, {anim::Layer{}});
            Animator* late = make_animator("ex20-late", ctrl20);
            Animator* on_time = make_animator("ex20-ontime", ctrl20);
            anim::set_bool(on_time, int32_t(h("Go")), true);
            // Step past exit_t (to 1.2 for e=1.0, 2.8 for e=2.5).
            const int pre_steps = exit_t > 2.0f ? 14 : 6;
            step(pre_steps, 0.2f);
            expect(current_state(on_time) == h("Dst"),
                   loop_clip ? (exit_t > 2.0f ? "looping e=2.5: fires when condition holds at crossing"
                                              : "looping e=1.0: fires when condition holds at crossing")
                             : (exit_t > 2.0f ? "non-looping e=2.5: fires when condition holds at crossing"
                                              : "non-looping e=1.0: fires when condition holds at crossing"));
            expect(current_state(late) == h("Src"), "late animator stays in Src while condition is false");
            anim::set_bool(late, int32_t(h("Go")), true);
            step(6, 0.2f);  // well past exit_t
            if (loop_clip) {
                expect(current_state(late) == h("Src"),
                       exit_t > 2.0f ? "looping e=2.5: late condition after crossing does not fire"
                                     : "looping e=1.0: late condition after crossing does not fire");
            } else {
                expect(current_state(late) == h("Dst"),
                       exit_t > 2.0f ? "non-looping e=2.5: late condition past exit time fires"
                                     : "non-looping e=1.0: late condition past exit time fires");
            }
            late->enabled = false;
            on_time->enabled = false;
            anim::behaviour_enabled_changed(late);
            anim::behaviour_enabled_changed(on_time);
        }
    }

    // 21. Negative speedMultiplier: state time advances by |authoredSpeed| * multiplier (signed by multiplier), clip
    //     samples signed, exit crossings and within-frame start points follow motion direction, and blends progress.
    {
        auto ramp_data = std::make_shared<anim::ClipData>();
        {
            anim::Binding b;
            b.path = h("body");
            b.attribute = h("m_Color.a");
            b.type_id = 212;
            ramp_data->bindings.push_back(b);
            add_streamed_curve(*ramp_data, {{0.0f, 0.0f}, {1.0f, 1.0f}}, true);
        }
        AnimationClip* ramp = make_clip("Ramp21", 1.0f, false, ramp_data);
        anim::State s_fwd = state("Fwd", 0);
        s_fwd.speed = 1.0f;
        s_fwd.speed_param = h("Mult");
        anim::Transition to_done_75 = go_to(1, {});
        to_done_75.has_exit_time = true;
        to_done_75.exit_time = 0.75f;
        anim::Transition to_done_50 = go_to(1, {when("BackExit")}, 0.4f);
        to_done_50.has_exit_time = true;
        to_done_50.exit_time = 0.5f;
        to_done_50.fixed_duration = false;
        s_fwd.transitions = {to_done_75, to_done_50};

        anim::StateMachine sm;
        sm.states = {s_fwd, state("Done", 0)};
        anim::Parameter mult_p = param("Mult", anim::kParamFloat);
        mult_p.default_float = 1.0f;
        RuntimeAnimatorController* ctrl21 =
            make_ctrl({ramp}, {mult_p, param("BackExit", anim::kParamBool)}, {sm}, {anim::Layer{}});

        GameObject* r21 = make_go("mult-root", nullptr);
        GameObject* b21 = make_go("body", r21->transform());
        auto* sr21 = new render::SpriteRenderer();
        b21->add_component(sr21);
        auto* a21 = new Animator();
        a21->controller = ctrl21;
        r21->add_component(a21);
        a21->ensure_initialized();

        step(3, 0.2f);  // nt = 0.6
        anim::StateInfo si21{};
        expect(anim::state_info(a21, 0, false, &si21) && near(si21.normalized_time, 0.6f) && near(sr21->color.a, 0.6f),
               "speedMultiplier +1: advances state and pose to 0.6");
        // Flip multiplier to -1 and step 0.2 -> state and pose move to 0.4; exit at 0.75 must NOT fire.
        anim::set_float(a21, int32_t(h("Mult")), -1.0f);
        step(1, 0.2f);
        expect(current_state(a21) == h("Fwd") && !anim::is_in_transition(a21, 0),
               "speedMultiplier -1: moving 0.6 -> 0.4 does not fire exit at 0.75");
        expect(anim::state_info(a21, 0, false, &si21) && near(si21.normalized_time, 0.4f) && near(sr21->color.a, 0.4f),
               "speedMultiplier -1: both state normalizedTime and pose move to 0.4");

        // Backward exit crossing with within-frame start point and normalized-duration blend progression.
        anim::set_float(a21, int32_t(h("Mult")), 1.0f);
        step(1, 0.2f);  // back up to 0.6
        anim::set_bool(a21, int32_t(h("BackExit")), true);
        anim::set_float(a21, int32_t(h("Mult")), -1.0f);
        step(1, 0.2f);  // 0.6 -> 0.4 crosses 0.5 halfway (rest = 0.5, |span|*rest/0.4 = 0.25)
        anim::TransitionInfo ti21{};
        expect(anim::is_in_transition(a21, 0) && anim::transition_info(a21, 0, &ti21) && near(ti21.normalized_time, 0.25f),
               "speedMultiplier -1: backward crossing at 0.5 starts normalized blend at 0.25 within the frame");
        step(1, 0.2f);  // progress -> 0.75
        expect(anim::is_in_transition(a21, 0) && anim::transition_info(a21, 0, &ti21) && near(ti21.normalized_time, 0.75f),
               "speedMultiplier -1: active normalized-duration blend keeps progressing while moving backwards");
        step(1, 0.2f);  // progress >= 1.0 -> completes to Done
        expect(!anim::is_in_transition(a21, 0) && current_state(a21) == h("Done"),
               "speedMultiplier -1: active blend completes to destination");

        retire_object(a21);
        retire_object(sr21);
        retire_object(b21);
        retire_object(r21);
        flush_graveyard();
        delete ctrl21;
        delete ramp;
    }

    // 22. Reverse AnimationEvents: fire in playback order, deduplicate step boundaries and clamped ends, and wrap
    //     across looping boundaries.
    {
        auto join = [](const std::vector<std::string>& v) {
            std::string s;
            for (size_t i = 0; i < v.size(); i++) {
                if (i) s += ',';
                s += v[i];
            }
            return s;
        };
        AnimationClip* rev_once =
            event_clip("RevOnce", 1.0f, false,
                       {{0.0f, "E00"}, {0.25f, "E25"}, {0.3f, "E30"}, {0.5f, "E50"}, {0.7f, "E70"}, {0.75f, "E75"}});
        AnimationClip* rev_loop = event_clip("RevLoop", 1.0f, true,
                                             {{0.0f, "L00"}, {0.125f, "L125"}, {0.75f, "L75"}, {0.875f, "L875"}});
        anim::State s_once = state("Once", 0);
        s_once.speed = 1.0f;
        s_once.speed_param = h("Mult");
        anim::State s_loop = state("Loop", 1);
        s_loop.speed = 1.0f;
        s_loop.speed_param = h("Mult");
        anim::StateMachine sm;
        sm.states = {s_once, s_loop};
        anim::Parameter mult_p = param("Mult", anim::kParamFloat);
        mult_p.default_float = 1.0f;
        RuntimeAnimatorController* ctrl22 = make_ctrl({rev_once, rev_loop}, {mult_p}, {sm}, {anim::Layer{}});
        Animator* a22 = make_animator("rev-events", ctrl22);
        g_log_target = a22->game_object;

        // Single reverse step 0.8 -> 0.2 fires interior events (0.75, 0.7, 0.5, 0.3, 0.25) in descending playback order.
        step(1, 0.8f);  // forward 0.0 -> 0.8
        g_event_log.clear();
        anim::set_float(a22, int32_t(h("Mult")), -1.0f);
        step(1, 0.6f);  // reverse 0.8 -> 0.2
        const std::string single = join(g_event_log);
        expect(single == "E75,E70,E50,E30,E25",
               "reverse events: 0.8 -> 0.2 fires events in descending playback order");

        // Endpoint dedup across consecutive reverse steps on exact binary boundaries (0.75 -> 0.5 -> 0.25 -> -0.25 -> -0.5).
        anim::play(a22, int32_t(h("Once")), 0, 0.75f, false);
        step(1, 0.0f);  // consume fresh at 0.75 (fires E75 once)
        g_event_log.clear();
        step(1, 0.25f);  // 0.75 -> 0.5 (E75 must not double-fire; E70, E50 fire)
        const std::string s1 = join(g_event_log);
        g_event_log.clear();
        step(1, 0.25f);  // 0.5 -> 0.25 (E50 must not double-fire; E30, E25 fire)
        const std::string s2 = join(g_event_log);
        g_event_log.clear();
        step(1, 0.5f);  // 0.25 -> -0.25 (E25 must not double-fire; E00 fires)
        const std::string s3 = join(g_event_log);
        g_event_log.clear();
        step(1, 0.25f);  // -0.25 -> -0.5 (clamped at 0: E00 must not double-fire)
        const std::string s4 = join(g_event_log);
        expect(s1 == "E70,E50" && s2 == "E30,E25" && s3 == "E00" && s4.empty(),
               "reverse events: consecutive steps deduplicate boundaries (0.75, 0.5, 0.25) and clamped 0.0");

        // Looping reverse wrap across 0.0 and exact wrap-boundary dedup at -1.0.
        anim::play(a22, int32_t(h("Loop")), 0, 0.25f, false);
        step(1, 0.0f);  // consume fresh at 0.25
        g_event_log.clear();
        step(1, 0.5f);  // 0.25 -> -0.25 across loop wrap 0.0 (crosses 0.125, 0.0, -0.125=0.875, -0.25=0.75)
        const std::string l1 = join(g_event_log);
        g_event_log.clear();
        step(1, 0.75f);  // -0.25 -> -1.0 (L75 at -0.25 must not double-fire; crosses -0.875=0.125 and -1.0=0.0)
        const std::string l2 = join(g_event_log);
        g_event_log.clear();
        step(1, 0.25f);  // -1.0 -> -1.25 (L00 at -1.0 must not double-fire; crosses -1.125=0.875 and -1.25=0.75)
        const std::string l3 = join(g_event_log);
        expect(l1 == "L125,L00,L875,L75" && l2 == "L125,L00" && l3 == "L875,L75",
               "reverse events: looping wrap fires in playback order and deduplicates wrap boundaries");

        g_log_target = nullptr;
        a22->enabled = false;
        anim::behaviour_enabled_changed(a22);
    }

    // 23. Compiled controller binding fast path: incremental CRC32 (including empty names & first-wins siblings),
    //     Euler + Quaternion slot sharing across clips, pooled SetActive(false)/SetActive(true) rebind capturing
    //     mutated defaults, mid-flight AnimatorOverrideController introducing a new path, and lazy culling.
    {
        // 23a. Incremental crc32_update parity across normal, empty-prefix, and empty-segment paths.
        auto inc_path = [](const std::vector<const char*>& parts) {
            uint32_t crc = 0xffffffffu;
            bool nonempty = false;
            for (const char* p : parts) {
                const size_t n = std::strlen(p);
                if (nonempty) crc = anim::crc32_update(crc, "/", 1);
                if (n > 0) crc = anim::crc32_update(crc, p, n);
                nonempty = nonempty || n > 0;
            }
            return crc ^ 0xffffffffu;
        };
        expect(inc_path({"A", "B", "C"}) == h("A/B/C") && inc_path({"", "leaf"}) == h("leaf") &&
                   inc_path({"A", "", "B"}) == h("A//B") && inc_path({"A", ""}) == h("A/") && inc_path({""}) == h(""),
               "fast-bind: incremental crc32_update matches crc32 including empty segments");

        // 23b. Scene with empty intermediate child, duplicate same-named siblings, Euler+Quat clips, and extra override target.
        GameObject* root23 = make_go("root23", nullptr);
        GameObject* empty_mid = make_go("", root23->transform());
        GameObject* empty_leaf = make_go("empty_leaf", empty_mid->transform());  // path "" + "empty_leaf" = "empty_leaf"
        GameObject* dup_a = make_go("dup", root23->transform());
        GameObject* dup_b = make_go("dup", root23->transform());
        GameObject* mid_a = make_go("A", root23->transform());
        GameObject* mid_empty = make_go("", mid_a->transform());
        GameObject* deep_b = make_go("B", mid_empty->transform());  // path "A//B"
        GameObject* extra = make_go("override_only", root23->transform());
        auto* extra_sr = new render::SpriteRenderer();
        extra->add_component(extra_sr);

        // Clip 0: Euler rotation on "dup", position x on "empty_leaf", position x on "A//B".
        auto d0 = std::make_shared<anim::ClipData>();
        {
            anim::Binding b_rot;
            b_rot.path = h("dup");
            b_rot.attribute = anim::kTransformEuler;
            b_rot.type_id = 4;
            b_rot.curves = 3;
            b_rot.first_curve = 0;
            anim::Binding b_el;
            b_el.path = h("empty_leaf");
            b_el.attribute = anim::kTransformPosition;
            b_el.type_id = 4;
            b_el.curves = 3;
            b_el.first_curve = 3;
            anim::Binding b_ab;
            b_ab.path = h("A//B");
            b_ab.attribute = anim::kTransformPosition;
            b_ab.type_id = 4;
            b_ab.curves = 3;
            b_ab.first_curve = 6;
            d0->bindings = {b_rot, b_el, b_ab};
            d0->constants = {0.0f, 0.0f, 90.0f, 5.0f, 0.0f, 0.0f, 7.0f, 0.0f, 0.0f};
        }
        AnimationClip* clip0 = make_clip("EulerClip", 1.0f, true, d0);

        // Clip 1: Quaternion rotation on "dup" (must collapse into the same Rotation slot as clip0's Euler).
        auto d1 = std::make_shared<anim::ClipData>();
        {
            const Quaternion q180 = anim::euler_degrees({0, 0, 180});
            anim::Binding b_quat;
            b_quat.path = h("dup");
            b_quat.attribute = anim::kTransformRotation;
            b_quat.type_id = 4;
            b_quat.curves = 4;
            b_quat.first_curve = 0;
            d1->bindings = {b_quat};
            d1->constants = {q180.x, q180.y, q180.z, q180.w};
        }
        AnimationClip* clip1 = make_clip("QuatClip", 1.0f, true, d1);

        // Override clip: animates "override_only" alpha (not present in base controller's unique_paths!).
        auto dov = std::make_shared<anim::ClipData>();
        {
            anim::Binding b_ov;
            b_ov.path = h("override_only");
            b_ov.attribute = h("m_Color.a");
            b_ov.type_id = 212;
            b_ov.first_curve = 0;
            dov->bindings = {b_ov};
            dov->constants = {0.25f};
        }
        AnimationClip* clip_ov = make_clip("OverrideClip", 1.0f, true, dov);

        anim::StateMachine sm23;
        anim::State s0 = state("S0", 0);
        anim::State s1 = state("S1", 1);
        s0.transitions.push_back(go_to(1, {when("Swap")}));
        sm23.states = {s0, s1};
        RuntimeAnimatorController* ctrl23 =
            make_ctrl({clip0, clip1}, {param("Swap", anim::kParamBool)}, {sm23}, {anim::Layer{}});
        auto* a23 = new Animator();
        root23->add_component(a23);
        a23->controller = ctrl23;
        a23->ensure_initialized();

        dup_a->transform()->local_rotation = {0, 0, 0, 1};
        dup_b->transform()->local_rotation = {0, 0, 0, 1};
        empty_leaf->transform()->local_position = {1.0f, 0.0f, 0.0f};
        deep_b->transform()->local_position = {2.0f, 0.0f, 0.0f};
        step(1, 0.1f);
        const Quaternion q90 = anim::euler_degrees({0, 0, 90});
        const Quaternion da_q = dup_a->transform()->local_rotation;
        const Quaternion db_q = dup_b->transform()->local_rotation;
        expect(std::fabs(da_q.x * q90.x + da_q.y * q90.y + da_q.z * q90.z + da_q.w * q90.w) > 0.9999f &&
                   near(db_q.w, 1.0f) && near(db_q.z, 0.0f),
               "fast-bind: filtered path walk binds first same-named sibling and leaves second untouched");
        expect(near(empty_leaf->transform()->local_position.x, 5.0f) &&
                   near(deep_b->transform()->local_position.x, 7.0f),
               "fast-bind: filtered path walk resolves empty-prefix ('empty_leaf') and empty-segment ('A//B') paths");

        // Switch to S1 (QuatClip): drives dup_a to 180 deg and restores empty_leaf/deep_b to their bound defaults (1, 2).
        anim::set_bool(a23, int32_t(h("Swap")), true);
        step(1, 0.1f);
        const Quaternion q180 = anim::euler_degrees({0, 0, 180});
        const Quaternion da_q1 = dup_a->transform()->local_rotation;
        expect(std::fabs(da_q1.x * q180.x + da_q1.y * q180.y + da_q1.z * q180.z + da_q1.w * q180.w) > 0.9999f &&
                   near(empty_leaf->transform()->local_position.x, 1.0f) &&
                   near(deep_b->transform()->local_position.x, 2.0f),
               "fast-bind: Euler and Quaternion bindings share one Rotation slot and write-defaults restores rest");

        // Mid-flight swap to AnimatorOverrideController replacing clip1 with clip_ov (new path not in base plan).
        auto* ov23 = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
        ov23->base_controller = ctrl23;
        ov23->overrides = {{clip1, clip_ov}};
        anim::set_controller(a23, ov23);
        step(1, 0.1f);
        expect(current_state(a23) == h("S1") && near(extra_sr->color.a, 0.25f),
               "fast-bind: mid-flight AnimatorOverrideController lazily resolves new paths while keeping state");

        // Pooled deactivate -> mutate scene defaults -> reactivate rebinds with fresh defaults and reset state.
        anim::set_controller(a23, ctrl23);
        step(1, 0.1f);
        player::set_active(root23, false);
        step(1, 0.1f);
        expect(a23->runtime == nullptr, "fast-bind: SetActive(false) drops runtime (recycled) when !keep_state_on_disable");
        empty_leaf->transform()->local_position = {11.0f, 0.0f, 0.0f};
        player::set_active(root23, true);
        step(1, 0.1f);  // enters S0 (fresh state), captures new default 11.0 for empty_leaf, writes 5.0
        expect(current_state(a23) == h("S0") && near(empty_leaf->transform()->local_position.x, 5.0f),
               "fast-bind: pooled reactivation resets to entry state and binds cleanly");
        anim::set_bool(a23, int32_t(h("Swap")), true);
        step(1, 0.1f);  // switches to S1 -> write-defaults must restore the newly captured 11.0 (not stale 1.0!)
        expect(near(empty_leaf->transform()->local_position.x, 11.0f),
               "fast-bind: pooled reactivation captures mutated scene defaults rather than stale pooled slots");

        // 23c. Lazy collect_renderers(): start at culling_mode=0 (AlwaysAnimate), switch to 2 (CullCompletely) mid-run.
        GameObject* cam23_go = make_go("cam23", nullptr);
        auto* cam23 = new Camera();
        cam23->orthographic = true;
        cam23->orthographic_size = 5.0f;
        cam23->culling_mask = 0xffffffffu;
        cam23_go->add_component(cam23);
        player::state.screen_width = 100;
        player::state.screen_height = 100;

        extra->transform()->local_position = {100.0f, 0.0f, 0.0f};  // off-screen
        anim::StateInfo before_cull{}, after_cull{}, after_vis{};
        anim::state_info(a23, 0, false, &before_cull);
        a23->culling_mode = 2;  // CullCompletely switched on after initial AlwaysAnimate bind
        step(1, 0.2f);
        anim::state_info(a23, 0, false, &after_cull);
        expect(near(after_cull.normalized_time, before_cull.normalized_time),
               "fast-bind: switching culling_mode 0 -> 2 lazily collects renderers and culls off-screen Animator");
        extra->transform()->local_position = {0.0f, 0.0f, 0.0f};  // move renderer back into camera view
        step(1, 0.2f);
        anim::state_info(a23, 0, false, &after_vis);
        expect(after_vis.normalized_time > after_cull.normalized_time + 0.1f,
               "fast-bind: moving lazily-collected renderer into camera view resumes Animator");

        retire_object(cam23);
        retire_object(cam23_go);
        retire_object(a23);
        retire_object(extra_sr);
        retire_object(extra);
        retire_object(deep_b);
        retire_object(mid_empty);
        retire_object(mid_a);
        retire_object(dup_b);
        retire_object(dup_a);
        retire_object(empty_leaf);
        retire_object(empty_mid);
        retire_object(root23);
        flush_graveyard();
        delete ov23;
        delete ctrl23;
        delete clip_ov;
        delete clip1;
        delete clip0;
    }

    // 24. Review regressions for compiled binding plan, bind-time hierarchy/renderer snapshots,
    //     unresolved script retry on Rebind, registered getter target invalidation, runtime pool isolation,
    //     and controller plan lifetime.
    {
        auto pos_binding = [](const char* path) {
            anim::Binding b;
            b.path = h(path);
            b.type_id = 4;
            b.attribute = anim::kTransformPosition;
            b.curves = 3;
            return b;
        };
        auto prop_binding = [](const char* path, int32_t type, const char* attribute) {
            anim::Binding b;
            b.path = h(path);
            b.type_id = type;
            b.attribute = h(attribute);
            return b;
        };
        auto one_state = [](std::initializer_list<AnimationClip*> clips) {
            anim::StateMachine machine;
            machine.states = {state("Loop", 0)};
            return make_ctrl(clips, {}, {machine}, {anim::Layer{}});
        };

        // 24a. Late override clip binds against the bind-time hierarchy snapshot (before rename/add).
        {
            auto* base_clip = make_clip("base", 1, true, std::make_shared<anim::ClipData>());
            auto* ctrl24 = one_state({base_clip});
            auto* a24 = make_animator("late override", ctrl24);
            auto* root24 = a24->game_object->transform();
            auto* original = make_go("original", root24)->transform();
            anim::update_one(a24, 0.1f);
            original->game_object->name = "renamed";
            auto* replacement = make_go("original", root24)->transform();
            auto* late = make_go("late", root24)->transform();

            auto data = std::make_shared<anim::ClipData>();
            data->bindings = {pos_binding("original"), pos_binding("late")};
            data->bindings[1].first_curve = 3;
            data->constants = {5, 0, 0, 7, 0, 0};
            auto* clip = make_clip("override", 1, true, data);
            auto* ov = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
            ov->base_controller = ctrl24;
            ov->overrides = {{base_clip, clip}};
            anim::set_controller(a24, ov);
            anim::update_one(a24, 0.1f);
            expect(near(original->local_position.x, 5) && near(replacement->local_position.x, 0) &&
                       near(late->local_position.x, 0),
                   "repro #362: late override uses the hierarchy from the original bind");
            anim::rebind(a24);
            anim::update_one(a24, 0.1f);
            expect(near(original->local_position.x, 0) && near(replacement->local_position.x, 5) &&
                       near(late->local_position.x, 7),
                   "repro #362: explicit rebind observes the new hierarchy");
            retire_object(a24);
            retire_object(late->game_object);
            retire_object(replacement->game_object);
            retire_object(original->game_object);
            retire_object(root24->game_object);
            retire_object(ov);
            retire_object(ctrl24);
            retire_object(clip);
            retire_object(base_clip);
            flush_graveyard();
        }

        // 24b. Renderer added after initial AlwaysAnimate bind is not picked up on culling_mode switch until Rebind.
        {
            auto* clip = make_clip("culling", 1, true, std::make_shared<anim::ClipData>());
            auto* ctrl24 = one_state({clip});
            auto* a24 = make_animator("late renderer", ctrl24);
            auto* cam_go = make_go("camera24", nullptr);
            auto* camera = new Camera();
            cam_go->add_component(camera);
            auto* renderer_go = make_go("renderer", a24->game_object->transform());
            anim::update_one(a24, 0.1f);
            anim::StateInfo before{}, after{};
            anim::state_info(a24, 0, false, &before);
            renderer_go->add_component(new render::SpriteRenderer());
            a24->culling_mode = 2;
            anim::update_one(a24, 0.2f);
            anim::state_info(a24, 0, false, &after);
            expect(near(before.normalized_time, after.normalized_time),
                   "repro #362: culling uses the renderer list from the original bind");
            retire_object(camera);
            retire_object(cam_go);
            retire_object(a24);
            retire_object(renderer_go);
            retire_object(ctrl24);
            retire_object(clip);
            flush_graveyard();
        }

        // 24c. Animator.Rebind() retries a MonoScript PPtr that was initially unresolved.
        {
            std::vector<uint8_t> metadata;
            auto u32 = [&](uint32_t x) {
                for (int i = 0; i != 4; ++i) metadata.push_back(uint8_t(x >> (8 * i)));
            };
            const char version[] = "6000.0.60f1";
            metadata.insert(metadata.end(), version, version + sizeof version);
            u32(5);
            metadata.push_back(0);
            u32(1);
            u32(115);  // MonoScript
            metadata.insert(metadata.end(), {0, 255, 255});
            metadata.resize(metadata.size() + 16, 0);
            u32(1);
            while (metadata.size() % 4) metadata.push_back(0);
            u32(1); u32(0);
            u32(0); u32(4); u32(0);
            u32(0); u32(0); metadata.push_back(0);
            const uint32_t offset = uint32_t(metadata.size()) + 20;
            std::vector<uint8_t> bytes;
            for (uint32_t n : {uint32_t(metadata.size()), offset + 4, 17u, offset})
                for (int i = 3; i >= 0; --i) bytes.push_back(uint8_t(n >> (8 * i)));
            bytes.resize(20, 0);
            bytes.insert(bytes.end(), metadata.begin(), metadata.end());
            bytes.resize(offset + 4, 0);
            auto file = serialize::SerializedFile::open(std::make_unique<serialize::MemoryFile>(std::move(bytes)),
                                                        "level99", nullptr);
            expect(file != nullptr, "repro #362: synthetic scene file opened");
            if (file) {
                file->release_object_table();
                static int script_tag = 0;
                static float script_val = 0;
                script_val = 0;
                auto* klass = reinterpret_cast<Il2CppClass*>(&script_tag);
                anim::register_float_property(114, "m_ReviewScript",
                                              +[](Component*) { return script_val; },
                                              +[](Component*, float v) { script_val = v; });
                auto data = std::make_shared<anim::ClipData>();
                data->file = file.get();
                data->bindings = {prop_binding("script", 114, "m_ReviewScript")};
                data->bindings[0].script_path_id = 1;
                data->constants = {42};
                auto* clip = make_clip("uses late MonoScript", 1, true, data);
                auto* ctrl24 = one_state({clip});
                auto* a24 = make_animator("late script", ctrl24);
                auto* go = make_go("script", a24->game_object->transform());
                auto* behaviour = new MonoBehaviour();
                behaviour->managed_class.store(klass);
                go->add_component(behaviour);
                anim::update_one(a24, 0.1f);
                expect(near(script_val, 0), "repro #362: initial missing MonoScript leaves the property alone");
                expect(file->ensure_object_table(), "repro #362: synthetic scene table reopened");
                assets::SceneLoadScope scope(file.get());
                auto* script = new MonoScript();
                script->name = "LateScript";
                script->script_class = klass;
                assets::adopt({file.get(), file->find(1)}, script);
                expect(data->resolve(0, 1) == script, "repro #362: reopened script reference resolves");
                anim::rebind(a24);
                anim::update_one(a24, 0.1f);
                expect(near(script_val, 42), "repro #362: explicit rebind retries an initially unresolved script");
                retire_object(behaviour);
                retire_object(go);
                retire_object(a24);
                retire_object(ctrl24);
                retire_object(clip);
                assets::forget_object(script);
                retire_object(script);
                flush_graveyard();
            }
        }

        // 24d. Reused write target retired by a registered getter whose value compares equal.
        {
            static bool retire_on_get = false;
            static render::SpriteRenderer* replacement_sr = nullptr;
            retire_on_get = false;
            replacement_sr = nullptr;
            anim::register_float_property(212, "m_ReviewProbe",
                                          +[](Component* c) {
                                              if (retire_on_get) {
                                                  retire_on_get = false;
                                                  const int32_t id = c->instance_id;
                                                  retire_object(c);
                                                  expect(set_instance_id(replacement_sr, id),
                                                         "repro #362: replacement acquired old target ID");
                                              }
                                              return 1.0f;
                                          },
                                          +[](Component*, float) {});
            auto data = std::make_shared<anim::ClipData>();
            data->bindings = {prop_binding("", 212, "m_ReviewProbe"), prop_binding("", 212, "m_Color.a")};
            data->bindings[1].first_curve = 1;
            data->constants = {1, 0.25f};
            auto* clip = make_clip("consecutive slots", 1, true, data);
            auto* ctrl24 = one_state({clip});
            auto* a24 = make_animator("target reuse", ctrl24);
            auto* original = new render::SpriteRenderer();
            a24->game_object->add_component(original);
            anim::update_one(a24, 0.1f);
            original->color.a = 0.75f;
            replacement_sr = new render::SpriteRenderer();
            a24->game_object->add_component(replacement_sr);
            replacement_sr->color.a = 1.0f;
            retire_on_get = true;
            anim::update_one(a24, 0.1f);
            expect(near(original->color.a, 0.75f) && near(replacement_sr->color.a, 0.25f),
                   "repro #362: each slot resolves current target after a registered getter");
            retire_object(replacement_sr);
            retire_object(a24);
            retire_object(ctrl24);
            retire_object(clip);
            flush_graveyard();
        }

        // 24e. Real CRC32 path collision (first depth-first wins) + clip unload/repopulate + per-clip PPtrs.
        {
            const char* a_name = "15794922237263109850";
            const char* b_name = "16677473087683584034";
            expect(h(a_name) == h(b_name), "repro #362: test names share a real CRC32 collision");
            auto data = std::make_shared<anim::ClipData>();
            data->bindings = {pos_binding(b_name), pos_binding("Missing")};
            data->bindings[1].first_curve = 3;
            data->constants = {3, 0, 0, 5, 0, 0};
            auto* clip = make_clip("collision", 1, true, data);
            auto* ctrl24 = one_state({clip});
            auto* a24 = make_animator("collision", ctrl24);
            auto* root24 = a24->game_object->transform();
            auto* first = make_go(a_name, root24)->transform();
            auto* second = make_go(b_name, root24)->transform();
            anim::update_one(a24, 0.1f);
            expect(near(first->local_position.x, 3) && near(second->local_position.x, 0),
                   "repro #362: first depth-first path wins CRC collision");
            auto* late = make_go("Missing", root24)->transform();
            anim::update_one(a24, 0.1f);
            expect(near(late->local_position.x, 0), "repro #362: existing clip keeps unbound path until rebind");
            anim::rebind(a24);
            anim::update_one(a24, 0.1f);
            expect(near(late->local_position.x, 5), "repro #362: rebind resolves formerly missing path");
            retire_object(a24);
            retire_object(late->game_object);
            retire_object(second->game_object);
            retire_object(first->game_object);
            retire_object(root24->game_object);
            retire_object(ctrl24);
            retire_object(clip);
            flush_graveyard();
        }

        // 24f. Clip unload and repopulate in controller->clips.
        {
            auto data = std::make_shared<anim::ClipData>();
            data->bindings = {pos_binding("original")};
            data->constants = {3, 0, 0};
            auto* clip = make_clip("old clip", 1, true, data);
            auto* ctrl24 = one_state({clip});
            auto* a24 = make_animator("clip reload", ctrl24);
            auto* root24 = a24->game_object->transform();
            auto* original = make_go("original", root24)->transform();
            auto* replacement = make_go("replacement", root24)->transform();
            anim::update_one(a24, 0.1f);
            expect(near(original->local_position.x, 3), "repro #362: original clip binds");
            retire_object(clip);
            flush_graveyard();
            expect(ctrl24->clips[0] == nullptr, "repro #362: clip destruction clears controller entry");
            anim::rebind(a24);
            anim::update_one(a24, 0.1f);
            expect(near(original->local_position.x, 0), "repro #362: rebind after unload clears old clip writes");
            auto replacement_data = std::make_shared<anim::ClipData>();
            replacement_data->bindings = {pos_binding("replacement")};
            replacement_data->constants = {7, 0, 0};
            auto* repl_clip = make_clip("replacement clip", 1, true, replacement_data);
            ctrl24->clips[0] = repl_clip;
            anim::update_one(a24, 0.1f);
            expect(near(replacement->local_position.x, 7), "repro #362: new clip binds lazily after load");
            anim::rebind(a24);
            anim::update_one(a24, 0.1f);
            expect(near(replacement->local_position.x, 7), "repro #362: rebind uses replacement clip");
            retire_object(a24);
            retire_object(replacement->game_object);
            retire_object(original->game_object);
            retire_object(root24->game_object);
            retire_object(ctrl24);
            retire_object(repl_clip);
            flush_graveyard();
        }

        // 24g. Shared slot preserves per-clip PPtr mapping and first_curve.
        {
            auto* first = new render::Sprite();
            auto* second = new render::Sprite();
            auto make_pptr_clip = [&](const char* name, render::Sprite* sprite, uint32_t first_curve) {
                auto data = std::make_shared<anim::ClipData>();
                auto b = prop_binding("rendered child", 212, "m_Sprite");
                b.custom_type = anim::kCustomSpriteRenderer;
                b.is_pptr = true;
                b.first_curve = first_curve;
                data->bindings = {b};
                data->constants.resize(first_curve + 1, 0);
                data->pptrs.resize(1);
                data->pptr_ids = {sprite->instance_id};
                data->pptr_resolved = {1};
                return make_clip(name, 1, true, data);
            };
            auto* c0 = make_pptr_clip("first PPtr", first, 0);
            auto* c1 = make_pptr_clip("second PPtr", second, 1);
            anim::StateMachine machine;
            auto initial = state("First", 0);
            initial.transitions = {go_to(1, {when("Swap")})};
            machine.states = {initial, state("Second", 1)};
            auto* ctrl24 = make_ctrl({c0, c1}, {param("Swap", anim::kParamBool)}, {machine}, {anim::Layer{}});
            auto* a24 = make_animator("PPtr bindings", ctrl24);
            auto* sr24 = new render::SpriteRenderer();
            auto* child24 = make_go("rendered child", a24->game_object->transform());
            child24->add_component(sr24);
            anim::update_one(a24, 0.1f);
            expect(sr24->sprite == first, "repro #362: first clip resolves its own object curve");
            anim::set_bool(a24, int32_t(h("Swap")), true);
            anim::update_one(a24, 0.1f);
            expect(sr24->sprite == second, "repro #362: shared slot preserves second clip PPtr and curve index");
            retire_object(a24);
            retire_object(sr24);
            retire_object(child24);
            retire_object(ctrl24);
            retire_object(c1);
            retire_object(c0);
            retire_object(second);
            retire_object(first);
            flush_graveyard();
        }

        // 24h. Runtime pool isolation + destroyed controller frees its cached binding plan.
        {
            auto data = std::make_shared<anim::ClipData>();
            data->bindings = {pos_binding("target")};
            data->constants = {5, 0, 0};
            auto* clip = make_clip("pool clip", 1, true, data);
            auto* empty_clip = make_clip("empty", 1, true, std::make_shared<anim::ClipData>());
            anim::StateMachine machine;
            machine.states = {state("Loop", 0), state("Empty", 1)};
            anim::Layer other_layer;
            other_layer.default_weight = 0.2f;
            auto p = param("Float", anim::kParamFloat);
            p.default_float = 0.3f;
            auto n = param("Int", anim::kParamInt);
            n.default_int = 7;
            auto* ctrl24 = make_ctrl({clip, empty_clip},
                                     {p, n, param("Bool", anim::kParamBool), param("Trigger", anim::kParamTrigger)},
                                     {machine}, {anim::Layer{}, other_layer});
            auto* donor = make_animator("pool donor", ctrl24);
            auto* source = make_go("target", donor->game_object->transform())->transform();
            source->local_position.x = 2;
            anim::update_one(donor, 0.35f);
            std::weak_ptr<const void> plan_weak = ctrl24->binding_plan;
            expect(!plan_weak.expired(), "repro #362: controller binding plan is cached while controller lives");
            anim::set_float(donor, int32_t(h("Float")), 8);
            anim::set_int(donor, int32_t(h("Int")), 9);
            anim::set_bool(donor, int32_t(h("Bool")), true);
            anim::set_trigger(donor, int32_t(h("Trigger")), true);
            anim::set_layer_weight(donor, 1, 0.8f);
            donor->keep_state_on_disable = true;
            player::set_active(donor->game_object, false);
            step(1, 0.1f);
            anim::StateInfo timing{};
            anim::state_info(donor, 0, false, &timing);
            expect(donor->runtime && near(timing.normalized_time, 0.35f) && near(anim::layer_weight(donor, 1), 0.8f) &&
                       near(anim::get_float(donor, int32_t(h("Float"))), 8),
                   "repro #362: keep state preserves donor runtime, time, weights and parameters");
            player::set_active(donor->game_object, true);
            anim::update_one(donor, 0.1f);
            donor->keep_state_on_disable = false;
            donor->write_defaults_on_disable = true;
            const void* donor_rt = donor->runtime.get();
            player::set_active(donor->game_object, false);
            step(1, 0.1f);
            expect(!donor->runtime, "repro #362: deactivated donor releases its runtime");
            retire_object(donor);
            retire_object(source->game_object);
            flush_graveyard();

            auto* receiver = make_animator("pool receiver", ctrl24);
            expect(receiver->runtime.get() == donor_rt, "repro #362: receiver reuses pooled runtime");
            auto* target = make_go("target", receiver->game_object->transform())->transform();
            target->local_position.x = 11;
            anim::state_info(receiver, 0, false, &timing);
            expect(near(timing.normalized_time, 0) && near(anim::layer_weight(receiver, 1), 0.2f) &&
                       near(anim::get_float(receiver, int32_t(h("Float"))), 0.3f) &&
                       anim::get_int(receiver, int32_t(h("Int"))) == 7 &&
                       !anim::get_bool(receiver, int32_t(h("Bool"))) && !anim::get_bool(receiver, int32_t(h("Trigger"))),
                   "repro #362: receiver starts with clean defaults after donor is destroyed");
            anim::update_one(receiver, 0.1f);
            anim::write_defaults(receiver);
            expect(near(target->local_position.x, 11), "repro #362: receiver captures its own write-defaults value");

            retire_object(receiver);
            retire_object(target->game_object);
            retire_object(ctrl24);
            flush_graveyard();
            expect(plan_weak.expired(), "repro #362: destroyed controller releases its cached binding plan");
            retire_object(empty_clip);
            retire_object(clip);
            flush_graveyard();
        }
    }

    // 25. anim::clip_weights(): single-clip fast path (steady + transition) and reusable output buffer.
    {
        auto* cw_a = event_clip("CW_A", 1.0f, true, {});
        auto* cw_b = event_clip("CW_B", 1.0f, true, {});
        anim::StateMachine sm;
        sm.states = {state("A", 0), state("B", 1)};
        auto* cw_ctrl = make_ctrl({cw_a, cw_b}, {}, {sm}, {anim::Layer{}});
        auto* cw_anim = make_animator("clip-weights", cw_ctrl);
        step(1, 0.0f);

        std::vector<anim::ClipWeight> out;
        anim::clip_weights(cw_anim, 0, false, out);
        expect(out.size() == 1 && out[0].clip == cw_a && near(out[0].weight, 1.0f),
               "clip_weights: single-clip steady state returns weight 1");

        // Reusing `out` for next clip when not in transition clears previous results.
        anim::clip_weights(cw_anim, 0, true, out);
        expect(out.empty(), "clip_weights: next clip is empty outside transition and clears reused buffer");

        // Mid-transition single-clip weights: current = 1 - progress, next = progress.
        anim::cross_fade(cw_anim, int32_t(h("B")), 1.0f, 0, 0.0f, 0.25f, false);
        step(1, 0.0f);
        anim::clip_weights(cw_anim, 0, false, out);
        expect(out.size() == 1 && out[0].clip == cw_a && near(out[0].weight, 0.75f),
               "clip_weights: current clip weight during transition is 1 - progress");
        anim::clip_weights(cw_anim, 0, true, out);
        expect(out.size() == 1 && out[0].clip == cw_b && near(out[0].weight, 0.25f),
               "clip_weights: next clip weight during transition is progress");

        retire_object(cw_anim);
        retire_object(cw_ctrl);
        retire_object(cw_b);
        retire_object(cw_a);
        flush_graveyard();
    }

    // 26. Fast-eval paths: fixed-update tracking, wrote_is_def + WriteDefaults overwrite, flush_graveyard target
    //     and PPtr cache invalidation, and single-clip -> WriteDefaults=false handoff.
    {
        auto pos_binding = [](const char* path) {
            anim::Binding b;
            b.path = path[0] ? h(path) : 0;
            b.type_id = 4;
            b.attribute = anim::kTransformPosition;
            b.curves = 3;
            return b;
        };
        auto sprite_binding = [](const char* path) {
            anim::Binding b;
            b.path = path[0] ? h(path) : 0;
            b.type_id = 212;
            b.attribute = 0;
            b.custom_type = anim::kCustomSpriteRenderer;
            b.is_pptr = true;
            b.curves = 1;
            return b;
        };
        auto one_state = [](std::vector<AnimationClip*> clips) {
            anim::StateMachine sm;
            sm.states = {state("Only", 0)};
            return make_ctrl(std::move(clips), {}, {sm}, {anim::Layer{}});
        };

        // 26a. Active AnimatePhysics (update_mode == 1) count & update_fixed() gating.
        auto fx_data = std::make_shared<anim::ClipData>();
        fx_data->bindings = {pos_binding("")};
        add_streamed_curve(*fx_data, {{0.0f, 0.0f}, {1.0f, 10.0f}}, true);
        fx_data->constants = {0.0f, 0.0f};
        auto* fx_clip = make_clip("FX", 1.0f, true, fx_data);
        auto* fx_ctrl = one_state({fx_clip});
        auto* fx_anim = make_animator("fixed-mode", fx_ctrl);
        Transform* fx_t = fx_anim->game_object->transform();
        const size_t fixed_before = anim::active_fixed_animator_count();
        anim::update(0.0f, 0.0f, 1.0f);
        expect(anim::active_fixed_animator_count() == fixed_before,
               "fast-eval: Normal-mode Animator does not increment active_fixed_animator_count");

        fx_anim->update_mode = 1;
        anim::update_mode_changed(fx_anim);
        expect(anim::active_fixed_animator_count() == fixed_before + 1,
               "fast-eval: switching to AnimatePhysics increments active_fixed_animator_count");
        anim::update_fixed(0.5f, 1.0f);
        expect(near(fx_t->local_position.x, 5.0f),
               "fast-eval: AnimatePhysics Animator advances during update_fixed()");

        fx_anim->update_mode = 0;
        anim::update_mode_changed(fx_anim);
        expect(anim::active_fixed_animator_count() == fixed_before,
               "fast-eval: switching back to Normal decrements active_fixed_animator_count");
        anim::update_fixed(0.25f, 1.0f);
        expect(near(fx_t->local_position.x, 5.0f),
               "fast-eval: Normal-mode Animator does not advance during update_fixed()");

        retire_object(fx_anim);
        retire_object(fx_ctrl);
        retire_object(fx_clip);
        flush_graveyard();

        // 26b. wrote_is_def fast path still enforces WriteDefaults over external mutations, survives flush_graveyard(),
        //      and preserves hold/wrote state when transitioning to a write_defaults=false state.
        auto clip_a_data = std::make_shared<anim::ClipData>();
        clip_a_data->bindings = {pos_binding("ChildA")};
        clip_a_data->constants = {2.0f, 0.0f, 0.0f};
        auto* clip_a = make_clip("OnlyA", 1.0f, true, clip_a_data);

        auto clip_b_data = std::make_shared<anim::ClipData>();
        clip_b_data->bindings = {pos_binding("ChildB")};
        clip_b_data->constants = {7.0f, 0.0f, 0.0f};
        auto* clip_b = make_clip("OnlyB", 1.0f, true, clip_b_data);

        auto clip_empty_data = std::make_shared<anim::ClipData>();
        auto* clip_empty = make_clip("Empty", 1.0f, true, clip_empty_data);

        anim::StateMachine sm26;
        anim::State st_a = state("A", 0);
        st_a.write_defaults = true;
        anim::State st_nowd = state("NoWD", 2);
        st_nowd.write_defaults = false;
        anim::State st_b = state("B", 1);
        st_b.write_defaults = true;
        sm26.states = {st_a, st_nowd, st_b};
        auto* ctrl26 = make_ctrl({clip_a, clip_b, clip_empty}, {}, {sm26}, {anim::Layer{}});
        auto* anim26 = make_animator("wd-fast", ctrl26);
        auto* child_a = make_go("ChildA", anim26->game_object->transform());
        auto* child_b = make_go("ChildB", anim26->game_object->transform());
        child_a->transform()->local_position.x = 1.0f;
        child_b->transform()->local_position.x = 3.0f;

        // Two frames in A: ChildA is animated (2.0), ChildB settles into wrote_is_def (default 3.0).
        anim::update_one(anim26, 0.1f);
        anim::update_one(anim26, 0.1f);
        expect(near(child_a->transform()->local_position.x, 2.0f) && near(child_b->transform()->local_position.x, 3.0f),
               "fast-eval: single-clip steady state writes animated ChildA and default ChildB");

        // External script mutates ChildB while ChildB is on the wrote_is_def fast path; WriteDefaults must restore it.
        child_b->transform()->local_position.x = 99.0f;
        anim::update_one(anim26, 0.1f);
        expect(near(child_b->transform()->local_position.x, 3.0f),
               "fast-eval: wrote_is_def fast path still restores WriteDefaults after external mutation");

        // Trigger a real graveyard flush (bumps graveyard_flush_epoch) and verify cached target pointers refresh cleanly.
        auto* dummy_go = new GameObject();
        retire_object(dummy_go);
        flush_graveyard();
        child_b->transform()->local_position.x = 77.0f;
        anim::update_one(anim26, 0.1f);
        expect(near(child_b->transform()->local_position.x, 3.0f),
               "fast-eval: slot target cache refreshes cleanly after flush_graveyard()");

        // Retiring ChildB mid-run does not crash and leaves ChildA animating cleanly.
        retire_object(child_b);
        anim::update_one(anim26, 0.1f);
        expect(near(child_a->transform()->local_position.x, 2.0f),
               "fast-eval: retired slot target is skipped safely before graveyard flush");
        flush_graveyard();
        anim::update_one(anim26, 0.1f);
        expect(near(child_a->transform()->local_position.x, 2.0f),
               "fast-eval: retired slot target stays skipped safely after graveyard flush");

        // Transitioning to NoWD leaves ChildA at 2.0 (doesn't revert) and respects subsequent external writes.
        anim::play(anim26, int32_t(h("NoWD")), 0, 0.0f, false);
        anim::update_one(anim26, 0.1f);
        expect(near(child_a->transform()->local_position.x, 2.0f),
               "fast-eval: single-clip -> write_defaults=false preserves last pose");

        retire_object(anim26);
        retire_object(child_a);
        retire_object(ctrl26);
        retire_object(clip_empty);
        retire_object(clip_b);
        retire_object(clip_a);
        flush_graveyard();

        // 26c. Fast PPtr cache handles sprite retirement + flush_graveyard cleanly.
        auto* sp_live = new render::Sprite();
        auto sp_data = std::make_shared<anim::ClipData>();
        sp_data->bindings = {sprite_binding("")};
        sp_data->constants = {0.0f};
        sp_data->pptrs = {{0, 1}};
        sp_data->pptr_ids = {sp_live->instance_id};
        sp_data->pptr_resolved = {1};
        auto* sp_clip = make_clip("PPtrFast", 1.0f, true, sp_data);
        auto* sp_ctrl = one_state({sp_clip});
        auto* sp_anim = make_animator("pptr-fast", sp_ctrl);
        auto* sp_sr = new render::SpriteRenderer();
        sp_anim->game_object->add_component(sp_sr);

        anim::update_one(sp_anim, 0.1f);
        expect(sp_sr->sprite == sp_live, "fast-eval: PPtr fast path binds live sprite");
        anim::update_one(sp_anim, 0.1f);
        expect(sp_sr->sprite == sp_live, "fast-eval: PPtr fast path keeps live sprite on cached hit");
        retire_object(sp_live);
        flush_graveyard();
        anim::update_one(sp_anim, 0.1f);
        expect(sp_sr->sprite == nullptr, "fast-eval: PPtr fast path clears sprite after retirement and flush");

        retire_object(sp_anim);
        retire_object(sp_sr);
        retire_object(sp_ctrl);
        retire_object(sp_clip);
        flush_graveyard();

        // 26d. Animation events fire exactly once during a single-layer fade into an empty state
        //      (motions.list.size() == 1 with c.weight < 1.0 falls through from the fast path to the general loop).
        {
            auto ev_data = std::make_shared<anim::ClipData>();
            ev_data->bindings = {pos_binding("")};
            ev_data->constants = {1.0f, 0.0f, 0.0f};
            anim::Event ev;
            ev.time = 0.5f;
            ev.function = "fade_hit";
            ev.message_options = 1;
            ev_data->events.push_back(ev);
            auto* ev_clip = make_clip("EvFade", 1.0f, false, ev_data);

            anim::State st_play = state("Play", 0);
            anim::State st_empty;
            st_empty.name_hash = h("Empty");
            st_empty.full_path_hash = h("Base Layer.Empty");
            anim::StateMachine sm_ev;
            sm_ev.states = {st_play, st_empty};
            auto* ev_ctrl = make_ctrl({ev_clip}, {}, {sm_ev}, {anim::Layer{}});
            auto* ev_anim = make_animator("fade-ev", ev_ctrl);

            static int fade_hit_count = 0;
            fade_hit_count = 0;
            anim::set_event_observer_for_test([](GameObject*, const anim::Event& e) {
                if (e.function == "fade_hit") fade_hit_count++;
            });

            anim::update_one(ev_anim, 0.0f);  // bind at nt = 0
            anim::cross_fade(ev_anim, int32_t(h("Empty")), 1.0f, 0, 0.0f, 0.0f, false);
            anim::update_one(ev_anim, 0.4f);  // nt = 0.4 (still before 0.5 event)
            expect(fade_hit_count == 0, "fast-eval: fade into empty state has not fired event before event time");
            anim::update_one(ev_anim, 0.2f);  // nt = 0.6 (crosses 0.5 event mid-fade with weight 0.4 < 1.0)
            expect(fade_hit_count == 1,
                   "fast-eval: single-layer fade into empty state fires crossed animation event exactly once");

            anim::set_event_observer_for_test(on_event);
            retire_object(ev_anim);
            retire_object(ev_ctrl);
            retire_object(ev_clip);
            flush_graveyard();
        }

        // 26e. Animated camera movement in an earlier Animator updates culling visibility for a later
        //      CullCompletely Animator in the same anim::update() pass (no stale cached camera rects).
        {
            player::state.screen_width = 100;
            player::state.screen_height = 100;

            auto* cam_go = make_go("cull-live-cam", nullptr);
            auto* cam = new Camera();
            cam->orthographic = true;
            cam->orthographic_size = 5.0f;
            cam->culling_mask = 0xffffffffu;
            cam_go->add_component(cam);

            // 1) Earlier CullCompletely Animator at x=0: populates CullingCache on every anim::update() call.
            auto* probe_clip = make_clip("Probe", 1.0f, true, std::make_shared<anim::ClipData>());
            auto* probe_ctrl = one_state({probe_clip});
            auto* probe_anim = make_animator("cull-probe", probe_ctrl);
            probe_anim->culling_mode = 2;
            auto* probe_sr = new render::SpriteRenderer();
            probe_anim->game_object->add_component(probe_sr);

            // 2) Middle AlwaysAnimate Animator: moves cam_go from x=0 to x=50 without running scripts.
            auto stay_data = std::make_shared<anim::ClipData>();
            stay_data->bindings = {pos_binding("")};
            stay_data->constants = {0.0f, 0.0f, 0.0f};
            auto* stay_clip = make_clip("CamStay", 1.0f, true, stay_data);

            auto move_data = std::make_shared<anim::ClipData>();
            move_data->bindings = {pos_binding("")};
            move_data->constants = {50.0f, 0.0f, 0.0f};
            auto* move_clip = make_clip("CamMove", 1.0f, true, move_data);

            anim::StateMachine sm_cam;
            sm_cam.states = {state("Stay", 0), state("Move", 1)};
            auto* cam_ctrl = make_ctrl({stay_clip, move_clip}, {}, {sm_cam}, {anim::Layer{}});
            auto* cam_anim = new Animator();
            cam_anim->controller = cam_ctrl;
            cam_go->add_component(cam_anim);

            // 3) Later CullCompletely Animator at x=50: off-screen when cam is at 0, on-screen once cam moves to 50.
            auto* target_clip = make_clip("Target", 1.0f, true, std::make_shared<anim::ClipData>());
            auto* target_ctrl = one_state({target_clip});
            auto* target_anim = make_animator("cull-target", target_ctrl);
            target_anim->culling_mode = 2;
            target_anim->game_object->transform()->local_position = {50.0f, 0.0f, 0.0f};
            auto* target_sr = new render::SpriteRenderer();
            target_anim->game_object->add_component(target_sr);

            // Frame 1: cam at x=0 -> target at x=50 is culled and does not advance.
            anim::StateInfo t0{}, t1{}, t2{};
            step(1, 0.2f);
            anim::state_info(target_anim, 0, false, &t0);
            step(1, 0.2f);
            anim::state_info(target_anim, 0, false, &t1);
            expect(near(t1.normalized_time, t0.normalized_time),
                   "fast-eval: off-screen CullCompletely Animator stays culled before camera moves");

            // Frame 2: cam_anim moves cam_go to x=50 in the same update() pass after probe_anim primed CullingCache.
            anim::play(cam_anim, int32_t(h("Move")), 0, 0.0f, false);
            step(1, 0.2f);
            anim::state_info(target_anim, 0, false, &t2);
            expect(near(cam_go->transform()->local_position.x, 50.0f) && t2.normalized_time > t1.normalized_time + 0.1f,
                   "fast-eval: CullCompletely Animator sees live camera movement from an earlier Animator in same pass");

            retire_object(target_sr);
            retire_object(target_anim);
            retire_object(target_ctrl);
            retire_object(target_clip);
            retire_object(cam_anim);
            retire_object(cam_ctrl);
            retire_object(move_clip);
            retire_object(stay_clip);
            retire_object(probe_sr);
            retire_object(probe_anim);
            retire_object(probe_ctrl);
            retire_object(probe_clip);
            retire_object(cam);
            retire_object(cam_go);
            flush_graveyard();
        }

        // 26f. Culled CullUpdateTransforms evaluation invalidates wrote_is_def when held value changes,
        //      so returning to a WriteDefaults state restores sb.hold to default before a later rest_value() blend.
        {
            player::state.screen_width = 100;
            player::state.screen_height = 100;

            auto* cam_go = make_go("cull-wd-cam", nullptr);
            auto* cam = new Camera();
            cam->orthographic = true;
            cam->orthographic_size = 5.0f;
            cam->culling_mask = 0xffffffffu;
            cam_go->add_component(cam);

            auto anim_x_data = std::make_shared<anim::ClipData>();
            anim_x_data->bindings = {pos_binding("ChildX")};
            anim_x_data->constants = {10.0f, 0.0f, 0.0f};
            auto* anim_x_clip = make_clip("AnimX", 1.0f, true, anim_x_data);
            auto* empty_clip = make_clip("EmptyWD", 1.0f, true, std::make_shared<anim::ClipData>());

            anim::State st_idle = state("Idle", 1);
            st_idle.write_defaults = true;
            anim::State st_move = state("Move", 0);
            st_move.write_defaults = true;
            anim::State st_hold = state("Hold", 1);
            st_hold.write_defaults = false;
            anim::StateMachine sm_wd;
            sm_wd.states = {st_idle, st_move, st_hold};
            auto* wd_ctrl = make_ctrl({anim_x_clip, empty_clip}, {}, {sm_wd}, {anim::Layer{}});
            auto* wd_anim = make_animator("cull-wd", wd_ctrl);
            wd_anim->culling_mode = 1;  // CullUpdateTransforms
            auto* wd_sr = new render::SpriteRenderer();
            wd_anim->game_object->add_component(wd_sr);
            auto* child_x = make_go("ChildX", wd_anim->game_object->transform());
            child_x->transform()->local_position.x = 3.0f;

            // 1) Visible in Idle (WriteDefaults=true, unanimated): sets wrote_is_def=true, hold=3, wrote=3.
            anim::update_one(wd_anim, 0.1f);
            expect(near(child_x->transform()->local_position.x, 3.0f),
                   "fast-eval: CullUpdateTransforms baseline holds default 3.0 in Idle");

            // 2) Move off-screen (write=false) and sample Move (animates ChildX to 10.0): updates hold=10,
            //    must clear wrote_is_def even though scene write is culled.
            wd_anim->game_object->transform()->local_position = {100.0f, 0.0f, 0.0f};
            anim::play(wd_anim, int32_t(h("Move")), 0, 0.0f, false);
            anim::update_one(wd_anim, 0.1f);
            expect(near(child_x->transform()->local_position.x, 3.0f),
                   "fast-eval: CullUpdateTransforms skips scene write while off-screen");

            // 3) Return on-screen in Idle (WriteDefaults=true, unanimated): must restore hold=3.0 (not skip via stale wrote_is_def).
            wd_anim->game_object->transform()->local_position = {0.0f, 0.0f, 0.0f};
            anim::play(wd_anim, int32_t(h("Idle")), 0, 0.0f, false);
            anim::update_one(wd_anim, 0.1f);

            // 4) Cross-fade Hold (wd=false) -> Idle (wd=true) at 0.5 progress (base_wd=0.5): rest_value() blends
            //    sb.hold with def (3.0). Stale hold=10.0 would produce 6.5; clean hold=3.0 keeps 3.0.
            anim::play(wd_anim, int32_t(h("Hold")), 0, 0.0f, false);
            anim::update_one(wd_anim, 0.0f);
            anim::cross_fade(wd_anim, int32_t(h("Idle")), 1.0f, 0, 0.0f, 0.5f, false);
            anim::update_one(wd_anim, 0.0f);
            expect(near(child_x->transform()->local_position.x, 3.0f),
                   "fast-eval: wrote_is_def cleared on culled evaluation so hold is restored to default 3.0");

            retire_object(child_x);
            retire_object(wd_sr);
            retire_object(wd_anim);
            retire_object(wd_ctrl);
            retire_object(empty_clip);
            retire_object(anim_x_clip);
            retire_object(cam);
            retire_object(cam_go);
            flush_graveyard();
        }
    }

    // 27. Per-Animator bind cache, override compiled plan, single-clip same-(clip, t) cache, FloatField, finalize().
    {
        auto pos_binding = [&](const char* path) {
            anim::Binding b;
            b.path = path && *path ? h(path) : 0;
            b.attribute = anim::kTransformPosition;
            b.type_id = 4;
            b.curves = 3;
            return b;
        };
        auto prop_binding = [&](const char* path, int32_t type_id, const char* attr) {
            anim::Binding b;
            b.path = path && *path ? h(path) : 0;
            b.attribute = h(attr);
            b.type_id = type_id;
            b.curves = 1;
            return b;
        };
        auto finalize_ctrl = [](RuntimeAnimatorController* c) {
            std::const_pointer_cast<anim::ControllerData>(c->data)->finalize();
        };

        // 27a & 27b: AnimatorBindCache hits across SetActive cycles, root reparent, and unrelated renames while
        // refreshing defaults, and invalidates on subtree structural mutations.
        {
            auto d_move = std::make_shared<anim::ClipData>();
            auto b_col_a = prop_binding("part", 212, "m_Color.a");
            b_col_a.first_curve = 3;
            d_move->bindings = {pos_binding("part"), b_col_a};
            d_move->constants = {10.0f, 0.0f, 0.0f, 0.25f};
            auto* c_move = make_clip("bc-move", 1.0f, true, d_move);

            auto d_idle = std::make_shared<anim::ClipData>();
            d_idle->bindings = {prop_binding("part", 212, "m_Color.r")};
            d_idle->constants = {0.5f};
            auto* c_idle = make_clip("bc-idle", 1.0f, true, d_idle);

            anim::StateMachine sm;
            auto s0 = state("Move", 0);
            s0.transitions = {go_to(1, {when("Idle")})};
            sm.states = {s0, state("Idle", 1)};
            auto* bc_ctrl = make_ctrl({c_move, c_idle}, {param("Idle", anim::kParamBool)}, {sm}, {anim::Layer{}});
            finalize_ctrl(bc_ctrl);
            expect(!bc_ctrl->data->needs_hold_tracking, "finalize: single-layer all-wd=true disables hold tracking");

            auto* pool_parent = make_go("pool-parent", nullptr);
            auto* unrelated = make_go("unrelated-orig", nullptr);
            auto* bc_root = make_go("bc-root", nullptr);
            auto* bc_part = make_go("part", bc_root->transform());
            auto* bc_sr = new render::SpriteRenderer();
            bc_sr->color = {1.0f, 1.0f, 1.0f, 0.8f};
            bc_part->add_component(bc_sr);
            auto* bc_anim = new Animator();
            bc_anim->controller = bc_ctrl;
            bc_root->add_component(bc_anim);
            bc_anim->ensure_initialized();

            step(1, 0.05f);
            const void* cache_ptr0 = bc_anim->bind_cache.get();
            expect(cache_ptr0 != nullptr && near(bc_part->transform()->local_position.x, 10.0f) &&
                       near(bc_sr->color.a, 0.25f),
                   "bind_cache: populated on first bind and drives FloatField + Position");

            // Deactivate, reparent root to pool container, rename unrelated object, mutate scene defaults, reactivate:
            // must STILL hit the exact same bind_cache AND capture the fresh scene defaults!
            player::set_active(bc_root, false);
            step(1, 0.05f);
            expect(!bc_anim->runtime && bc_anim->bind_cache.get() == cache_ptr0,
                   "bind_cache: survives pooled SetActive(false) while runtime drops");
            bc_root->transform()->set_parent(pool_parent->transform());
            unrelated->name = "unrelated-renamed";
            bc_part->transform()->local_position.x = 3.5f;
            bc_sr->color.a = 0.9f;
            player::set_active(bc_root, true);
            anim::set_bool(bc_anim, int32_t(h("Idle")), true);
            step(1, 0.05f);
            expect(bc_anim->bind_cache.get() == cache_ptr0,
                   "bind_cache: survives root reparent and unrelated object rename");
            expect(near(bc_part->transform()->local_position.x, 3.5f) && near(bc_sr->color.a, 0.9f) &&
                       near(bc_sr->color.r, 0.5f),
                   "bind_cache: hit captures fresh modified scene defaults for wd=1 slots");

            // Invalidation on direct child rename (CompactName overwrite) and new matching child.
            player::set_active(bc_root, false);
            step(1, 0.05f);
            bc_part->name = "renamed";
            auto* bc_part2 = make_go("part", bc_root->transform());
            auto* bc_sr2 = new render::SpriteRenderer();
            bc_sr2->color.a = 0.7f;
            bc_part2->add_component(bc_sr2);
            player::set_active(bc_root, true);
            step(1, 0.05f);
            const void* cache_ptr1 = bc_anim->bind_cache.get();
            expect(cache_ptr1 != nullptr && cache_ptr1 != cache_ptr0 &&
                       near(bc_part2->transform()->local_position.x, 10.0f) && near(bc_sr2->color.a, 0.25f),
                   "bind_cache: invalidated by child rename and add_child, binds new matching child");

            // Invalidation on direct rename of an empty-named child.
            auto* bc_empty = make_go("", bc_root->transform());
            player::set_active(bc_root, false);
            step(1, 0.05f);
            player::set_active(bc_root, true);
            step(1, 0.05f);
            const void* cache_ptr2 = bc_anim->bind_cache.get();
            player::set_active(bc_root, false);
            step(1, 0.05f);
            bc_empty->name = "later_named";
            player::set_active(bc_root, true);
            step(1, 0.05f);
            const void* cache_ptr3 = bc_anim->bind_cache.get();
            expect(cache_ptr3 != nullptr && cache_ptr3 != cache_ptr2,
                   "bind_cache: invalidated by direct CompactName write on empty-named child");

            // Invalidation on reparenting a child out of the subtree.
            player::set_active(bc_root, false);
            step(1, 0.05f);
            bc_part2->transform()->set_parent(nullptr);
            player::set_active(bc_root, true);
            step(1, 0.05f);
            const void* cache_ptr4 = bc_anim->bind_cache.get();
            expect(cache_ptr4 != nullptr && cache_ptr4 != cache_ptr3,
                   "bind_cache: invalidated when child is reparented");
            bc_part2->transform()->set_parent(bc_root->transform());

            // Invalidation on apply_root_motion toggle and anim::rebind().
            player::set_active(bc_root, false);
            step(1, 0.05f);
            bc_anim->apply_root_motion = true;
            player::set_active(bc_root, true);
            step(1, 0.05f);
            const void* cache_ptr5 = bc_anim->bind_cache.get();
            expect(cache_ptr5 != nullptr && cache_ptr5 != cache_ptr4,
                   "bind_cache: invalidated on apply_root_motion toggle");
            bc_anim->apply_root_motion = false;
            anim::rebind(bc_anim);
            expect(!bc_anim->bind_cache, "bind_cache: anim::rebind() clears cached bind");
            step(1, 0.05f);

            // Invalidation on retiring the controller.
            retire_object(bc_ctrl);
            expect(!bc_anim->bind_cache && bc_anim->controller == nullptr,
                   "bind_cache: retiring controller clears Animator::bind_cache");

            retire_object(bc_anim);
            retire_object(bc_sr2);
            retire_object(bc_part2);
            retire_object(bc_empty);
            retire_object(bc_sr);
            retire_object(bc_part);
            retire_object(bc_root);
            retire_object(unrelated);
            retire_object(pool_parent);
            retire_object(c_idle);
            retire_object(c_move);
            flush_graveyard();
        }

        // 27c: AnimatorOverrideController compiled plan + live override mutation + controller swap.
        {
            auto d0 = std::make_shared<anim::ClipData>();
            d0->bindings = {pos_binding("leaf")};
            d0->constants = {1.0f, 0.0f, 0.0f};
            auto* c0 = make_clip("ov-base", 1.0f, true, d0);

            auto d1 = std::make_shared<anim::ClipData>();
            d1->bindings = {pos_binding("leaf")};
            d1->constants = {2.0f, 0.0f, 0.0f};
            auto* c1 = make_clip("ov-alt1", 1.0f, true, d1);

            auto d2 = std::make_shared<anim::ClipData>();
            d2->bindings = {pos_binding("leaf")};
            d2->constants = {3.0f, 0.0f, 0.0f};
            auto* c2 = make_clip("ov-alt2", 1.0f, true, d2);

            anim::StateMachine sm;
            sm.states = {state("Play", 0)};
            auto* base_ctrl = make_ctrl({c0}, {}, {sm}, {anim::Layer{}});
            finalize_ctrl(base_ctrl);

            auto* ov_ctrl = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
            ov_ctrl->base_controller = base_ctrl;
            ov_ctrl->overrides = {{c0, c1}};

            auto* ov_root = make_go("ov-root", nullptr);
            auto* ov_leaf = make_go("leaf", ov_root->transform())->transform();
            auto* ov_anim = new Animator();
            ov_anim->controller = ov_ctrl;
            ov_root->add_component(ov_anim);
            ov_anim->ensure_initialized();

            step(1, 0.05f);
            expect(ov_ctrl->binding_plan != nullptr && near(ov_leaf->local_position.x, 2.0f),
                   "override plan: compiles binding plan and plays overridden clip");

            // Live mutation of overrides while Animator stays active must switch immediately.
            ov_ctrl->overrides = {{c0, c2}};
            step(1, 0.05f);
            expect(near(ov_leaf->local_position.x, 3.0f),
                   "override plan: live override mutation switches clip immediately");

            // Swapping controller back to base via set_controller preserves runtime and plays base clip.
            anim::set_controller(ov_anim, base_ctrl);
            step(1, 0.05f);
            expect(near(ov_leaf->local_position.x, 1.0f),
                   "override plan: set_controller back to base plays base clip");

            retire_object(ov_anim);
            retire_object(ov_leaf->game_object);
            retire_object(ov_root);
            retire_object(ov_ctrl);
            retire_object(base_ctrl);
            retire_object(c2);
            retire_object(c1);
            retire_object(c0);
            flush_graveyard();
        }

        // 27d: Single-clip same-(clip, t) cache, external mutation overwrite, PPtr retirement, wd=false hold.
        {
            auto* sp_live = new render::Sprite();
            auto d_clamp = std::make_shared<anim::ClipData>();
            auto b_sp = prop_binding("viz", 212, "m_Sprite");
            b_sp.custom_type = anim::kCustomSpriteRenderer;
            b_sp.is_pptr = true;
            b_sp.first_curve = 0;
            auto b_x = pos_binding("viz");
            b_x.first_curve = 1;
            d_clamp->bindings = {b_sp, b_x};
            d_clamp->constants = {0.0f, 4.0f, 0.0f, 0.0f};
            d_clamp->pptrs.resize(1);
            d_clamp->pptr_ids = {sp_live->instance_id};
            d_clamp->pptr_resolved = {1};
            auto* c_clamp = make_clip("sc-clamp", 0.1f, false, d_clamp);

            auto d_other = std::make_shared<anim::ClipData>();
            d_other->bindings = {prop_binding("viz", 212, "m_Color.g")};
            d_other->constants = {0.2f};
            auto* c_other = make_clip("sc-other", 1.0f, true, d_other);

            anim::StateMachine sm;
            auto st_clamp = state("Clamp", 0);
            st_clamp.write_defaults = true;
            st_clamp.transitions = {go_to(1, {when("NoWD")})};
            auto st_nowd = state("NoWD", 1);
            st_nowd.write_defaults = false;
            sm.states = {st_clamp, st_nowd};
            auto* sc_ctrl = make_ctrl({c_clamp, c_other}, {param("NoWD", anim::kParamBool)}, {sm}, {anim::Layer{}});
            finalize_ctrl(sc_ctrl);
            expect(sc_ctrl->data->needs_hold_tracking, "finalize: state with write_defaults=false enables hold tracking");

            auto* sc_root = make_go("sc-root", nullptr);
            auto* sc_viz = make_go("viz", sc_root->transform());
            auto* sc_sr = new render::SpriteRenderer();
            sc_sr->color = {1.0f, 0.8f, 1.0f, 1.0f};
            sc_viz->add_component(sc_sr);
            auto* sc_anim = new Animator();
            sc_anim->controller = sc_ctrl;
            sc_root->add_component(sc_anim);
            sc_anim->ensure_initialized();

            // Advance past end of non-looping clip so t clamps at 0.1 on every subsequent frame.
            step(3, 0.05f);
            expect(near(sc_viz->transform()->local_position.x, 4.0f) && sc_sr->sprite == sp_live &&
                       near(sc_sr->color.g, 0.8f),
                   "single-clip cache: initial clamped pose writes position, sprite, and default color.g");

            // External script mutates both animated slot and wd=1 slot: same-(clip, t) hit must still overwrite both!
            sc_viz->transform()->local_position.x = 99.0f;
            sc_sr->color.g = 0.1f;
            step(1, 0.05f);
            expect(near(sc_viz->transform()->local_position.x, 4.0f) && near(sc_sr->color.g, 0.8f),
                   "single-clip cache: same-(clip, t) still overwrites external edits on animated and wd=1 slots");

            // Retiring the Sprite while (clip, t) is unchanged must invalidate cache and clear sprite immediately.
            retire_object(sp_live);
            flush_graveyard();
            step(1, 0.05f);
            expect(sc_sr->sprite == nullptr,
                   "single-clip cache: PPtr retirement invalidates cache and clears SpriteRenderer");

            // Transition to wd=false state: un-animated position.x must NOT reset to default (stays 4.0).
            anim::set_bool(sc_anim, int32_t(h("NoWD")), true);
            step(1, 0.05f);
            expect(near(sc_viz->transform()->local_position.x, 4.0f) && near(sc_sr->color.g, 0.2f),
                   "single-clip cache: write_defaults=false leaves un-animated slots untouched");

            retire_object(sc_anim);
            retire_object(sc_sr);
            retire_object(sc_viz);
            retire_object(sc_root);
            retire_object(sc_ctrl);
            retire_object(c_other);
            retire_object(c_clamp);
            flush_graveyard();
        }

        // 27e: Kind::FloatField direct read/write across CanvasGroup, Camera, and SpriteRenderer.m_Size.
        {
            auto d_ff = std::make_shared<anim::ClipData>();
            auto b_cg = prop_binding("ui", 225, "m_Alpha");
            b_cg.first_curve = 0;
            auto b_cam = prop_binding("cam", 20, "orthographic size");
            b_cam.first_curve = 1;
            auto b_sx = prop_binding("sr", 212, "m_Size.x");
            b_sx.first_curve = 2;
            d_ff->bindings = {b_cg, b_cam, b_sx};
            d_ff->constants = {0.42f, 7.5f, 3.25f};
            auto* c_ff = make_clip("ff-clip", 1.0f, true, d_ff);

            anim::StateMachine sm;
            sm.states = {state("FF", 0)};
            auto* ff_ctrl = make_ctrl({c_ff}, {}, {sm}, {anim::Layer{}});
            finalize_ctrl(ff_ctrl);

            auto* ff_root = make_go("ff-root", nullptr);
            auto* ui_go = make_go("ui", ff_root->transform());
            auto* cg = new render::CanvasGroup();
            cg->alpha = 0.9f;
            ui_go->add_component(cg);
            auto* cam_go = make_go("cam", ff_root->transform());
            auto* cam = new Camera();
            cam->orthographic_size = 5.0f;
            cam_go->add_component(cam);
            auto* sr_go = make_go("sr", ff_root->transform());
            auto* sr_ff = new render::SpriteRenderer();
            sr_ff->size = {1.0f, 2.0f};
            sr_go->add_component(sr_ff);

            auto* ff_anim = new Animator();
            ff_anim->controller = ff_ctrl;
            ff_root->add_component(ff_anim);
            ff_anim->ensure_initialized();

            step(1, 0.05f);
            expect(near(cg->alpha, 0.42f) && near(cam->orthographic_size, 7.5f) && near(sr_ff->size.x, 3.25f),
                   "FloatField: drives CanvasGroup.m_Alpha, Camera.orthographic size, and SpriteRenderer.m_Size.x");
            anim::write_defaults(ff_anim);
            expect(near(cg->alpha, 0.9f) && near(cam->orthographic_size, 5.0f) && near(sr_ff->size.x, 1.0f),
                   "FloatField: write_defaults restores exact pre-bind values");

            retire_object(ff_anim);
            retire_object(sr_ff);
            retire_object(sr_go);
            retire_object(cam);
            retire_object(cam_go);
            retire_object(cg);
            retire_object(ui_go);
            retire_object(ff_root);
            retire_object(ff_ctrl);
            retire_object(c_ff);
            flush_graveyard();
        }
    }

    // 28. Discrete activation/enable pulse recovery (m_IsActive / m_Enabled shorter than one frame step).
    {
        const anim::DiscretePulseMode saved_mode = anim::discrete_pulse_mode();
        auto finalize_ctrl = [](RuntimeAnimatorController* c) {
            std::const_pointer_cast<anim::ControllerData>(c->data)->finalize();
        };

        static GameObject* g_pulse_watch_go = nullptr;
        static std::vector<std::string>* g_pulse_log = nullptr;
        static bool g_pulse_hook_installed = false;
        if (!g_pulse_hook_installed) {
            g_pulse_hook_installed = true;
            add_game_object_activity_hook([](GameObject* go) {
                if (g_pulse_watch_go && go == g_pulse_watch_go && g_pulse_log)
                    g_pulse_log->push_back(go->active_self() ? "GO:ON" : "GO:OFF");
            });
        }
        std::vector<std::string> pulse_log;
        g_pulse_log = &pulse_log;

        auto make_active_binding = [](const char* path, uint32_t curve) {
            anim::Binding b;
            b.path = path[0] ? h(path) : 0;
            b.attribute = h("m_IsActive");
            b.type_id = 1;
            b.curves = 1;
            b.first_curve = curve;
            return b;
        };
        auto make_enabled_binding = [](const char* path, int32_t type_id, uint32_t curve) {
            anim::Binding b;
            b.path = path[0] ? h(path) : 0;
            b.attribute = h("m_Enabled");
            b.type_id = type_id;
            b.curves = 1;
            b.first_curve = curve;
            return b;
        };

        // 28a: t=0 entry ON-pulse [0, 0.0167) with dt=0.02 (and AnimationEvent ordering).
        {
            auto d_atk = std::make_shared<anim::ClipData>();
            add_streamed_curve(*d_atk, {{0.0f, 1.0f}, {0.0167f, 0.0f}}, false);
            d_atk->bindings = {make_active_binding("Sound", 0)};
            anim::Event ev;
            ev.time = 0.01f;
            ev.function = "OnSwingEvent";
            ev.message_options = 1;
            d_atk->events.push_back(ev);
            auto* c_atk = make_clip("Atk", 0.4f, false, d_atk);

            auto d_idle = std::make_shared<anim::ClipData>();
            auto* c_idle = make_clip("Idle", 1.0f, true, d_idle);

            anim::StateMachine sm;
            sm.states = {state("Idle", 0), state("Atk", 1)};
            auto* pctrl = make_ctrl({c_idle, c_atk}, {}, {sm}, {anim::Layer{}});
            finalize_ctrl(pctrl);

            auto* proot = make_go("pulse-root", nullptr);
            auto* snd = make_go("Sound", proot->transform());
            auto* snd_obs = new render::SpriteRenderer();
            snd->add_component(snd_obs);
            player::set_active(snd, false);
            auto* panim = new Animator();
            panim->controller = pctrl;
            proot->add_component(panim);
            panim->ensure_initialized();

            g_pulse_watch_go = snd;
            g_log_target = proot;

            // Off mode: dt=0.02 skips [0, 0.0167).
            anim::set_discrete_pulse_mode(anim::DiscretePulseMode::Off);
            pulse_log.clear();
            anim::play(panim, int32_t(h("Atk")), 0, 0.0f, false);
            step(1, 0.02f);
            expect(!snd->active_self() && pulse_log.empty(),
                   "pulse 28a: Off mode skips t=0 16.7ms m_IsActive pulse at dt=20ms");

            // EntryOnly mode: dt=0.02 activates on frame 0 (before AnimationEvent), deactivates on frame 1.
            anim::set_discrete_pulse_mode(anim::DiscretePulseMode::EntryOnly);
            pulse_log.clear();
            g_event_log.clear();
            anim::play(panim, int32_t(h("Idle")), 0, 0.0f, false);
            step(1, 0.02f);
            pulse_log.clear();
            g_event_log.clear();
            anim::set_event_observer_for_test([](GameObject* go, const anim::Event& e) {
                on_event(go, e);
                if (g_pulse_log && g_log_target && go == g_log_target) g_pulse_log->push_back("EV:" + e.function);
            });
            anim::play(panim, int32_t(h("Atk")), 0, 0.0f, false);
            step(1, 0.02f);
            const bool f0_active = snd->active_self();
            step(1, 0.02f);
            const bool f1_inactive = !snd->active_self();
            anim::set_event_observer_for_test(on_event);
            expect(f0_active && f1_inactive && pulse_log.size() == 3 && pulse_log[0] == "GO:ON" &&
                       pulse_log[1] == "EV:OnSwingEvent" && pulse_log[2] == "GO:OFF",
                   "pulse 28a: EntryOnly activates t=0 pulse before AnimationEvent and deactivates on next frame");

            // 60+ fps (dt=0.01): hits pulse naturally without double-firing.
            pulse_log.clear();
            anim::play(panim, int32_t(h("Atk")), 0, 0.0f, false);
            step(1, 0.01f);
            step(1, 0.01f);
            expect(pulse_log.size() == 2 && pulse_log[0] == "GO:ON" && pulse_log[1] == "GO:OFF",
                   "pulse 28a: dt=10ms hits t=0 pulse naturally once with no double fire");

            // Single huge step jumping all the way past clip end (clamped t=0.4): still deactivates on frame 1
            // (verifies single-clip same-pose cache is invalidated when a pulse fires).
            pulse_log.clear();
            anim::play(panim, int32_t(h("Atk")), 0, 0.0f, false);
            step(1, 0.5f);
            const bool clamp_f0 = snd->active_self();
            step(1, 0.05f);
            const bool clamp_f1 = !snd->active_self();
            expect(clamp_f0 && clamp_f1 && pulse_log.size() == 2 && pulse_log[0] == "GO:ON" && pulse_log[1] == "GO:OFF",
                   "pulse 28a: single-clip cache invalidated so clamped-end pulse deactivates on next frame");

            g_pulse_watch_go = nullptr;
            g_log_target = nullptr;
            retire_object(panim);
            retire_object(snd_obs);
            retire_object(snd);
            retire_object(proot);
            retire_object(pctrl);
            retire_object(c_atk);
            retire_object(c_idle);
            flush_graveyard();
        }

        // 28b + 28c: Mid-clip ON-pulse (m_IsActive + Behaviour/Renderer m_Enabled) and mid-clip OFF-pulse (1->0->1).
        {
            auto d_mid = std::make_shared<anim::ClipData>();
            // curve 0: m_IsActive ON-pulse [0.20, 0.2167)
            add_streamed_curve(*d_mid, {{0.0f, 0.0f}, {0.20f, 1.0f}, {0.2167f, 0.0f}}, false);
            // curve 1: Behaviour m_Enabled ON-pulse [0.20, 0.2167)
            add_streamed_curve(*d_mid, {{0.0f, 0.0f}, {0.20f, 1.0f}, {0.2167f, 0.0f}}, false);
            // curve 2: Renderer m_Enabled ON-pulse [0.20, 0.2167)
            add_streamed_curve(*d_mid, {{0.0f, 0.0f}, {0.20f, 1.0f}, {0.2167f, 0.0f}}, false);
            // curve 3: m_IsActive OFF-pulse 1 -> 0 -> 1 at [0.40, 0.4167)
            add_streamed_curve(*d_mid, {{0.0f, 1.0f}, {0.40f, 0.0f}, {0.4167f, 1.0f}}, false);
            d_mid->bindings = {
                make_active_binding("OnPulse", 0),
                make_enabled_binding("Beh", 20, 1),     // Camera (Behaviour)
                make_enabled_binding("Ren", 212, 2),    // SpriteRenderer (Renderer)
                make_active_binding("OffPulse", 3),
            };
            auto* c_mid = make_clip("Mid", 1.0f, false, d_mid);

            anim::StateMachine sm;
            sm.states = {state("Mid", 0)};
            auto* mctrl = make_ctrl({c_mid}, {}, {sm}, {anim::Layer{}});
            finalize_ctrl(mctrl);

            auto* mroot = make_go("mid-root", nullptr);
            auto* on_go = make_go("OnPulse", mroot->transform());
            auto* on_go_emitter = new render::SpriteRenderer();  // an emitter: bare Transforms are never replayed
            on_go->add_component(on_go_emitter);
            player::set_active(on_go, false);
            auto* beh_go = make_go("Beh", mroot->transform());
            auto* beh = new Camera();
            beh->enabled = false;
            beh_go->add_component(beh);
            auto* ren_go = make_go("Ren", mroot->transform());
            auto* ren = new render::SpriteRenderer();
            ren->enabled = false;
            ren_go->add_component(ren);
            auto* off_go = make_go("OffPulse", mroot->transform());
            auto* off_obs = new render::SpriteRenderer();
            off_go->add_component(off_obs);
            player::set_active(off_go, false);

            auto* manim = new Animator();
            manim->controller = mctrl;
            mroot->add_component(manim);
            manim->ensure_initialized();

            // EntryOnly: mid-clip pulses a long step jumps over are skipped (only the step end is sampled).
            anim::set_discrete_pulse_mode(anim::DiscretePulseMode::EntryOnly);
            anim::play(manim, int32_t(h("Mid")), 0, 0.0f, false);
            step(1, 0.18f);
            g_pulse_watch_go = off_go;
            pulse_log.clear();
            step(1, 0.05f);  // 0.18 -> 0.23 jumps over [0.20, 0.2167)
            expect(!on_go->active_self() && !beh->enabled && !ren->enabled,
                   "pulse 28b: EntryOnly skips mid-clip ON-pulses (only the step end is sampled)");
            step(1, 0.15f);  // 0.23 -> 0.38
            pulse_log.clear();
            step(1, 0.05f);  // 0.38 -> 0.43 jumps over OFF-pulse [0.40, 0.4167)
            expect(off_go->active_self() && pulse_log.empty(),
                   "pulse 28c: EntryOnly skips mid-clip OFF-pulse (only the step end is sampled)");

            // Always: mid-clip ON-pulses activate for 1 frame then deactivate; mid-clip OFF-pulse toggles OFF->ON.
            anim::set_discrete_pulse_mode(anim::DiscretePulseMode::Always);
            anim::play(manim, int32_t(h("Mid")), 0, 0.0f, false);
            step(1, 0.18f);
            step(1, 0.05f);  // 0.18 -> 0.23
            // A Camera is no emitter (presentation_only): its pulse stays skipped.
            const bool on_frame = on_go->active_self() && !beh->enabled && ren->enabled;
            step(1, 0.05f);  // 0.23 -> 0.28
            const bool off_next = !on_go->active_self() && !beh->enabled && !ren->enabled;
            expect(on_frame && off_next,
                   "pulse 28b: Always recovers mid-clip m_IsActive/Renderer ON-pulses for 1 frame, not a Camera's m_Enabled");

            step(1, 0.10f);  // 0.28 -> 0.38
            pulse_log.clear();
            step(1, 0.05f);  // 0.38 -> 0.43 jumps over [0.40, 0.4167)
            expect(off_go->active_self() && pulse_log.size() == 2 && pulse_log[0] == "GO:OFF" &&
                       pulse_log[1] == "GO:ON",
                   "pulse 28c: Always retriggers mid-clip 1->0->1 OFF-pulse via OnDisable then OnEnable");

            g_pulse_watch_go = nullptr;
            retire_object(manim);
            retire_object(off_obs);
            retire_object(off_go);
            retire_object(ren);
            retire_object(ren_go);
            retire_object(beh);
            retire_object(beh_go);
            retire_object(on_go_emitter);
            retire_object(on_go);
            retire_object(mroot);
            retire_object(mctrl);
            retire_object(c_mid);
            flush_graveyard();
        }

        // 28h: entry OFF->ON restart pulse (0 for one frame from t=0, then 1), the commonest authored pattern: an
        // emitter left active by the previous play must still hear OnDisable -> OnEnable when the state is re-entered.
        {
            auto d_rs = std::make_shared<anim::ClipData>();
            add_streamed_curve(*d_rs, {{0.0f, 0.0f}, {0.0167f, 1.0f}}, false);
            d_rs->bindings = {make_active_binding("Emitter", 0)};
            auto* c_rs = make_clip("Restart", 0.5f, false, d_rs);

            anim::StateMachine sm;
            sm.states = {state("Restart", 0)};
            auto* rctrl = make_ctrl({c_rs}, {}, {sm}, {anim::Layer{}});
            finalize_ctrl(rctrl);

            auto* rroot = make_go("restart-root", nullptr);
            auto* em = make_go("Emitter", rroot->transform());
            auto* em_obs = new render::SpriteRenderer();
            em->add_component(em_obs);
            auto* ranim = new Animator();
            ranim->controller = rctrl;
            rroot->add_component(ranim);
            ranim->ensure_initialized();
            g_pulse_watch_go = em;

            anim::set_discrete_pulse_mode(anim::DiscretePulseMode::Off);
            anim::play(ranim, int32_t(h("Restart")), 0, 0.0f, false);
            step(1, 0.1f);  // settle: active
            pulse_log.clear();
            anim::play(ranim, int32_t(h("Restart")), 0, 0.0f, false);
            step(1, 0.02f);
            expect(em->active_self() && pulse_log.empty(),
                   "pulse 28h: Off mode never restarts an active emitter at dt=20ms");

            anim::set_discrete_pulse_mode(anim::DiscretePulseMode::EntryOnly);
            pulse_log.clear();
            anim::play(ranim, int32_t(h("Restart")), 0, 0.0f, false);
            step(1, 0.02f);
            const bool entry_restart = em->active_self() && pulse_log.size() == 2 && pulse_log[0] == "GO:OFF" &&
                                       pulse_log[1] == "GO:ON";
            pulse_log.clear();
            step(1, 0.02f);
            expect(entry_restart && em->active_self() && pulse_log.empty(),
                   "pulse 28h: EntryOnly restarts the emitter once on entry at dt=20ms");

            pulse_log.clear();
            anim::play(ranim, int32_t(h("Restart")), 0, 0.0f, false);
            step(1, 0.01f);
            step(1, 0.01f);
            expect(em->active_self() && pulse_log.size() == 2 && pulse_log[0] == "GO:OFF" && pulse_log[1] == "GO:ON",
                   "pulse 28h: dt=10ms samples the restart naturally, once");

            g_pulse_watch_go = nullptr;
            retire_object(ranim);
            retire_object(em_obs);
            retire_object(em);
            retire_object(rroot);
            retire_object(rctrl);
            retire_object(c_rs);
            flush_graveyard();
        }

        // 28i: Timeline step intervals (anim::timeline_clip_interval): only a step played linearly inside the clip's
        // body has one; extrapolated ends remap local time and must not look like a step over the source.
        {
            PlayableDirector::AnimationClipState c;
            c.start = 1.0;
            c.end = 1.3;  // trimmed: source 0.0 .. 0.3
            c.post_mode = 1;  // Hold
            c.post_time = 5.0;
            double p = 0, q = 0;
            bool fresh = true;
            expect(anim::timeline_clip_interval(c, 1.1, 1.2, p, q, fresh) && near(float(p), 0.1f) &&
                       near(float(q), 0.2f) && !fresh,
                   "pulse 28i: a step inside the clip's body is its linear source interval");
            expect(!anim::timeline_clip_interval(c, 1.48, 1.5, p, q, fresh),
                   "pulse 28i: a step in post-extrapolation Hold has no interval (no endless replay of a later pulse)");
            expect(!anim::timeline_clip_interval(c, 1.25, 1.5, p, q, fresh),
                   "pulse 28i: a step leaving the body into Hold has no interval");
            expect(anim::timeline_clip_interval(c, 0.9, 1.05, p, q, fresh) && near(float(p), 0.0f) &&
                       near(float(q), 0.05f) && fresh,
                   "pulse 28i: entering from before the clip (no pre-extrapolation) is a fresh entry at clip_in");
            c.pre_mode = 1;  // Hold
            c.pre_time = 1.0;
            expect(!anim::timeline_clip_interval(c, 0.9, 1.05, p, q, fresh),
                   "pulse 28i: entering from pre-extrapolation Hold has no interval (it was already sampled)");
            expect(!anim::timeline_clip_interval(c, 1.2, 1.1, p, q, fresh),
                   "pulse 28i: time going backwards has no interval");
            c.post_mode = 2;  // Loop
            expect(!anim::timeline_clip_interval(c, 1.5, 1.55, p, q, fresh),
                   "pulse 28i: a step in post-extrapolation Loop has no interval");
        }

        // 28j: an Animator stopped (kept state or not) between a replayed ON pulse and its pending OFF still turns
        // the target off, so it can't stay on when the state it resumes doesn't write that binding.
        {
            auto d_atk = std::make_shared<anim::ClipData>();
            add_streamed_curve(*d_atk, {{0.0f, 1.0f}, {0.0167f, 0.0f}}, false);
            d_atk->bindings = {make_active_binding("Sound", 0)};
            auto* c_atk = make_clip("Atk", 0.4f, false, d_atk);
            anim::StateMachine sm;
            sm.states = {state("Atk", 0)};
            auto* jctrl = make_ctrl({c_atk}, {}, {sm}, {anim::Layer{}});
            finalize_ctrl(jctrl);

            auto* jroot = make_go("stop-root", nullptr);
            auto* snd = make_go("Sound", jroot->transform());
            auto* snd_obs = new render::SpriteRenderer();
            snd->add_component(snd_obs);
            player::set_active(snd, false);
            auto* janim = new Animator();
            janim->controller = jctrl;
            janim->write_defaults_on_disable = false;
            jroot->add_component(janim);
            janim->ensure_initialized();
            anim::set_discrete_pulse_mode(anim::DiscretePulseMode::EntryOnly);

            for (int keep = 1; keep >= 0; keep--) {
                janim->keep_state_on_disable = keep != 0;
                anim::play(janim, int32_t(h("Atk")), 0, 0.0f, false);
                step(1, 0.02f);
                const bool replayed = snd->active_self();
                player::set_behaviour_enabled(janim, false);
                step(1, 0.02f);  // note_inactive
                expect(replayed && !snd->active_self(),
                       keep ? "pulse 28j: disabling (keepAnimatorStateOnDisable) finishes the pending OFF"
                            : "pulse 28j: disabling (state dropped) finishes the pending OFF");
                player::set_behaviour_enabled(janim, true);
                step(1, 0.02f);
            }
            anim::play(janim, int32_t(h("Atk")), 0, 0.0f, false);
            step(1, 0.02f);
            const bool replayed = snd->active_self();
            anim::reset(janim);
            expect(replayed && !snd->active_self(), "pulse 28j: reset() finishes the pending OFF");

            retire_object(janim);
            retire_object(snd_obs);
            retire_object(snd);
            retire_object(jroot);
            retire_object(jctrl);
            retire_object(c_atk);
            flush_graveyard();
        }

        // 28k: gameplay stays as sampled: never replayed on physics (a collider here or below) or on a bare
        // state-flag GameObject; replayed on an emitter.
        {
            auto d_k = std::make_shared<anim::ClipData>();
            for (int i = 0; i < 4; i++) add_streamed_curve(*d_k, {{0.0f, 0.0f}, {0.20f, 1.0f}, {0.2167f, 0.0f}}, false);
            d_k->bindings = {make_active_binding("Hit", 0), make_active_binding("Flag", 1),
                             make_active_binding("Fx", 2), make_active_binding("FxHit", 3)};
            auto* c_k = make_clip("K", 1.0f, false, d_k);
            anim::StateMachine sm;
            sm.states = {state("K", 0)};
            auto* kctrl = make_ctrl({c_k}, {}, {sm}, {anim::Layer{}});
            finalize_ctrl(kctrl);

            auto* kroot = make_go("k-root", nullptr);
            auto* hit = make_go("Hit", kroot->transform());
            auto* hit_box = new physics2d::Collider2D(ClassID::BoxCollider2D);
            hit->add_component(hit_box);
            auto* flag = make_go("Flag", kroot->transform());
            auto* fx = make_go("Fx", kroot->transform());
            auto* fx_sr = new render::SpriteRenderer();
            fx->add_component(fx_sr);
            auto* fxhit = make_go("FxHit", kroot->transform());
            auto* fxhit_sr = new render::SpriteRenderer();
            fxhit->add_component(fxhit_sr);
            auto* fxhit_child = make_go("Box", fxhit->transform());
            auto* fxhit_box = new physics2d::Collider2D(ClassID::BoxCollider2D);
            fxhit_child->add_component(fxhit_box);
            for (GameObject* g : {hit, flag, fx, fxhit}) player::set_active(g, false);
            auto* kanim = new Animator();
            kanim->controller = kctrl;
            kroot->add_component(kanim);
            kanim->ensure_initialized();

            anim::set_discrete_pulse_mode(anim::DiscretePulseMode::Always);
            anim::play(kanim, int32_t(h("K")), 0, 0.0f, false);
            step(1, 0.18f);
            step(1, 0.05f);  // 0.18 -> 0.23 jumps over [0.20, 0.2167)
            expect(fx->active_self() && !hit->active_self() && !flag->active_self() && !fxhit->active_self(),
                   "pulse 28k: Always replays the emitter only, not a collider, a bare flag or an emitter over a "
                   "collider");

            retire_object(kanim);
            retire_object(fxhit_box);
            retire_object(fxhit_child);
            retire_object(fxhit_sr);
            retire_object(fxhit);
            retire_object(fx_sr);
            retire_object(fx);
            retire_object(flag);
            retire_object(hit_box);
            retire_object(hit);
            retire_object(kroot);
            retire_object(kctrl);
            retire_object(c_k);
            flush_graveyard();
        }

        // 28d: Blend tree (dominant clip with t=0 pulse) + 28f: transition to write_defaults=false cleans up pulse.
        {
            auto d_bt0 = std::make_shared<anim::ClipData>();
            add_streamed_curve(*d_bt0, {{0.0f, 1.0f}, {0.0167f, 0.0f}}, false);
            d_bt0->bindings = {make_active_binding("Swing", 0)};
            auto* c_bt0 = make_clip("BT0", 0.4f, false, d_bt0);

            auto d_bt1 = std::make_shared<anim::ClipData>();
            add_streamed_curve(*d_bt1, {{0.0f, 1.0f}, {0.0167f, 0.0f}}, false);
            d_bt1->bindings = {make_active_binding("Swing", 0)};
            auto* c_bt1 = make_clip("BT1", 0.4f, false, d_bt1);

            auto d_nowd = std::make_shared<anim::ClipData>();
            auto* c_nowd = make_clip("NoWD", 1.0f, true, d_nowd);

            anim::State st_bt;
            st_bt.name_hash = h("BlendAtk");
            st_bt.full_path_hash = h("Base Layer.BlendAtk");
            st_bt.blend_tree_index = {0};
            anim::BlendTree bt;
            anim::BlendNode root_n;
            root_n.type = anim::kBlend1D;
            root_n.param_x = h("Dir");
            root_n.children = {1, 2};
            root_n.thresholds = {0.0f, 1.0f};
            anim::BlendNode l0;
            l0.clip_index = 0;
            anim::BlendNode l1;
            l1.clip_index = 1;
            bt.nodes = {root_n, l0, l1};
            st_bt.blend_trees.push_back(bt);

            anim::State st_nowd = state("NoWD", 2);
            st_nowd.write_defaults = false;

            anim::StateMachine sm;
            sm.states = {st_nowd, st_bt};
            auto* bctrl = make_ctrl({c_bt0, c_bt1, c_nowd}, {param("Dir", anim::kParamFloat)}, {sm}, {anim::Layer{}});
            finalize_ctrl(bctrl);

            auto* broot = make_go("bt-root", nullptr);
            auto* swing = make_go("Swing", broot->transform());
            auto* swing_emitter = new render::SpriteRenderer();  // an emitter: bare Transforms are never replayed
            swing->add_component(swing_emitter);
            player::set_active(swing, false);
            auto* banim = new Animator();
            banim->controller = bctrl;
            broot->add_component(banim);
            banim->ensure_initialized();

            anim::set_discrete_pulse_mode(anim::DiscretePulseMode::EntryOnly);
            anim::set_float(banim, int32_t(h("Dir")), 0.3f);
            anim::play(banim, int32_t(h("BlendAtk")), 0, 0.0f, false);
            step(1, 0.02f);
            const bool bt_f0 = swing->active_self();
            // Switch immediately to write_defaults=false state that does not animate Swing: pending_pulse_off must
            // still turn Swing off on this next evaluation.
            anim::play(banim, int32_t(h("NoWD")), 0, 0.0f, false);
            step(1, 0.02f);
            const bool bt_f1_off = !swing->active_self();
            expect(bt_f0 && bt_f1_off,
                   "pulse 28d/f: blend-tree t=0 pulse activates and pending_pulse_off deactivates under write_defaults=false");

            retire_object(banim);
            retire_object(swing_emitter);
            retire_object(swing);
            retire_object(broot);
            retire_object(bctrl);
            retire_object(c_nowd);
            retire_object(c_bt1);
            retire_object(c_bt0);
            flush_graveyard();
        }

        // 28e: Looping clip seam-spanning run [0.9, 1.0) U [0.0, 0.1) must not false-fire across normal wrap,
        // and must recover when a huge step jumps over the entire [0.9, 1.1) run.
        {
            auto d_loop = std::make_shared<anim::ClipData>();
            add_streamed_curve(*d_loop, {{0.0f, 1.0f}, {0.1f, 0.0f}, {0.9f, 1.0f}}, false);
            d_loop->bindings = {make_active_binding("Seam", 0)};
            auto* c_loop = make_clip("SeamLoop", 1.0f, true, d_loop);

            anim::StateMachine sm;
            sm.states = {state("SeamLoop", 0)};
            auto* lctrl = make_ctrl({c_loop}, {}, {sm}, {anim::Layer{}});
            finalize_ctrl(lctrl);

            auto* lroot = make_go("loop-root", nullptr);
            auto* seam = make_go("Seam", lroot->transform());
            auto* seam_emitter = new render::SpriteRenderer();  // an emitter: bare Transforms are never replayed
            seam->add_component(seam_emitter);
            player::set_active(seam, false);
            auto* lanim = new Animator();
            lanim->controller = lctrl;
            lroot->add_component(lanim);
            lanim->ensure_initialized();

            anim::set_discrete_pulse_mode(anim::DiscretePulseMode::Always);
            anim::play(lanim, int32_t(h("SeamLoop")), 0, 0.95f, false);
            step(1, 0.0f);  // t=0.95 -> ON
            const bool at_95 = seam->active_self();
            step(1, 0.17f);  // 0.95 -> 1.12 (wrapped 0.12 -> OFF; must NOT falsely treat [0,0.1) as missed)
            const bool at_112 = !seam->active_self();
            // Now step to 0.85 (OFF), then huge step 0.27 -> 1.12 jumping completely over [0.9, 1.1).
            anim::play(lanim, int32_t(h("SeamLoop")), 0, 0.85f, false);
            step(1, 0.0f);
            step(1, 0.27f);  // 0.85 -> 1.12 jumps over entire [0.9, 1.1)
            const bool jumped_on = seam->active_self();
            step(1, 0.05f);  // 1.12 -> 1.17 -> OFF
            const bool jumped_off = !seam->active_self();
            expect(at_95 && at_112 && jumped_on && jumped_off,
                   "pulse 28e: looping seam-spanning run avoids false trigger on normal wrap and recovers when jumped");

            retire_object(lanim);
            retire_object(seam_emitter);
            retire_object(seam);
            retire_object(lroot);
            retire_object(lctrl);
            retire_object(c_loop);
            flush_graveyard();
        }

        // 28g: Timeline AnimationTrack missed mid-clip ON-pulse.
        {
            auto d_tl = std::make_shared<anim::ClipData>();
            add_streamed_curve(*d_tl, {{0.0f, 0.0f}, {0.20f, 1.0f}, {0.2167f, 0.0f}}, false);
            d_tl->bindings = {make_active_binding("Cue", 0)};
            auto* c_tl = make_clip("TlCue", 1.0f, false, d_tl);

            auto* troot = make_go("tl-pulse-root", nullptr);
            auto* cue = make_go("Cue", troot->transform());
            auto* cue_emitter = new render::SpriteRenderer();  // an emitter: bare Transforms are never replayed
            cue->add_component(cue_emitter);
            player::set_active(cue, false);
            auto* tanim = new Animator();
            troot->add_component(tanim);
            tanim->ensure_initialized();

            anim::set_discrete_pulse_mode(anim::DiscretePulseMode::Always);
            anim::TimelineSample s0{c_tl->instance_id, 0.18f, 1.0f, 0.0f, 0.18f, false, true, true};
            anim::set_timeline_pose(tanim, 9991, {{s0}});
            anim::apply_timeline_now(tanim);
            const bool tl_before = !cue->active_self();
            anim::TimelineSample s1{c_tl->instance_id, 0.23f, 1.0f, 0.18f, 0.23f, false, true, false};
            anim::set_timeline_pose(tanim, 9991, {{s1}});
            anim::apply_timeline_now(tanim);
            const bool tl_hit = cue->active_self();
            anim::TimelineSample s2{c_tl->instance_id, 0.28f, 1.0f, 0.23f, 0.28f, false, true, false};
            anim::set_timeline_pose(tanim, 9991, {{s2}});
            anim::apply_timeline_now(tanim);
            const bool tl_after = !cue->active_self();
            expect(tl_before && tl_hit && tl_after,
                   "pulse 28g: Timeline AnimationTrack recovers missed mid-clip pulse for 1 frame");

            anim::release_timeline(tanim, 9991);
            retire_object(tanim);
            retire_object(cue_emitter);
            retire_object(cue);
            retire_object(troot);
            retire_object(c_tl);
            flush_graveyard();
        }

        g_pulse_log = nullptr;
        anim::set_discrete_pulse_mode(saved_mode);
    }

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
