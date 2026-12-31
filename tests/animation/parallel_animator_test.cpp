// Headless differential test. All actors of a given type share clip data, including
// streamed segments, reference poses and PPtr mappings, but start at different phases.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "animation/animation.h"
#include "animation/animator_internal.h"
#include "animation/humanoid.h"
#include "animation/objects.h"
#include "core/frame_workers.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/objects.h"
#include "render/sprite.h"
#include "test_runner.h"

using namespace radical;

namespace {
int failures = 0;
void check(bool ok, const char* name) {
    if (!ok) {
        std::printf("FAIL %s\n", name);
        ++failures;
    }
}

uint32_t hash(const std::string& s) { return anim::crc32(s); }
std::string bone(int i) { return "Joint" + std::to_string(i); }
constexpr int bones = 55;
constexpr int actors = 18;
constexpr float dt = 1.f / 30;

GameObject* object(const std::string& name, Transform* parent = nullptr) {
    auto* go = new GameObject();
    go->name = name;
    auto* t = new Transform();
    go->add_component(t);
    if (parent) t->set_parent(parent, false);
    return go;
}

struct Actor {
    Animator* a;
    std::vector<Transform*> transforms;
    render::SpriteRenderer* renderer;
};

enum class Scenario { Trigger, Prebind, Parameter, LateClip, Rig };

struct Scene {
    Avatar avatar;
    render::Sprite sprites[2];
    std::vector<std::unique_ptr<AnimationClip>> clips;
    std::vector<std::unique_ptr<RuntimeAnimatorController>> controllers;
    std::vector<Actor> group;
    bool mutated = false;
    Scenario scenario{};
    float observed = 0;

    AnimationClip* make_clip(bool human, int variant, bool event, bool motion = false) {
        auto d = std::make_shared<anim::ClipData>();
        d->loop_time = true;
        d->stop = 1;
        d->seg_begin.push_back(0);
        auto curve = [&](float start, float slope) {
            d->segs.push_back({0, .02f, -.03f, slope, start});
            d->segs.push_back({.35f, -.01f, .01f, -slope, start + slope * .35f});
            d->seg_begin.push_back(uint32_t(d->segs.size()));
            ++d->streamed_count;
        };
        auto binding = [&](anim::Binding b) {
            b.first_curve = d->streamed_count;
            d->bindings.push_back(b);
        };
        const int animator = int(ClassID::Animator);
        const float sign = variant ? -1.f : 1.f;
        if (human) {
            for (uint32_t attr = 0; attr < anim::HumanRig::channels; ++attr) {
                binding({0, attr, animator, anim::kCustomAnimatorMuscle});
                curve(anim::human_default(attr) + .015f * (attr % 23), sign * .5f);
            }
        } else {
            if (motion) {
                for (uint32_t attr : {0u, 4u, 6u}) {
                    binding({0, attr, animator, anim::kCustomAnimatorMuscle});
                    curve(anim::human_default(attr), attr == 6 ? 0.f : sign * .5f);
                }
            } else {
                binding({0, anim::kTransformPosition, 4, 0, false, false, 3});
                for (int k = 0; k < 3; ++k) curve(.1f, sign * (k + 1));
            }
            for (int i = 0; i < bones; ++i) {
                const uint32_t path = hash(bone(i));
                if (i % 3) {
                    binding({path, anim::kTransformEuler, 4, uint8_t(i % 6), false, false, 3});
                    for (int k = 0; k < 3; ++k) curve(float(i + 2*k), sign * (40 + k));
                } else {
                    binding({path, anim::kTransformRotation, 4, 0, false, false, 4});
                    for (int k = 0; k < 4; ++k) curve(sign * (k == 3 ? 1.f : .1f), .3f);
                }
            }
        }
        binding({0, hash("Output"), animator});
        curve(.1f, sign);
        if (!human) {
            d->continuous_streamed_count = d->streamed_count;
            binding({0, 0, int(ClassID::SpriteRenderer), anim::kCustomSpriteRenderer, true});
            curve(float(variant), 0);
            d->segs.back().d = float(1-variant);
            d->pptrs.resize(2);
            d->pptr_ids = {sprites[0].instance_id, sprites[1].instance_id};
            d->pptr_resolved = {1, 1};
            binding({hash(bone(0)), anim::kTransformScale, 4, 0, false, false, 3});
            d->constants = {1.25f, .9f, 1};
            if (variant) {
                d->loop_deltas.resize(d->bindings.size());
                d->loop_deltas[0].x = -.5f;
            }
        }
        if (event) {
            auto& e = d->events.emplace_back();
            e.time = .02f;
            e.function = "Mutate";
            e.message_options = 1;
        }
        auto& c = clips.emplace_back(std::make_unique<AnimationClip>());
        c->data = d;
        c->length = 1;
        c->loop_time = true;
        return c.get();
    }

    RuntimeAnimatorController* controller(bool human, bool multi, bool event = false, bool motion = false) {
        auto& c = controllers.emplace_back(std::make_unique<RuntimeAnimatorController>(ClassID::AnimatorController));
        c->clips = {make_clip(human, 0, event, motion), make_clip(human, 1, false, motion)};
        auto d = std::make_shared<anim::ControllerData>();
        d->parameters = {{hash("Mix"), anim::kParamFloat, .32f}, {hash("Output"), anim::kParamFloat},
                         {hash("Go"), anim::kParamTrigger}};
        d->needs_hold_tracking = false;
        for (int i = 0; i < (multi ? 3 : 1); ++i) {
            auto& layer = d->layers.emplace_back();
            layer.state_machine = i;
            layer.ik_pass = human && !i;
            if (i) {
                layer.blending = i == 1 ? anim::kLayerOverride : anim::kLayerAdditive;
                layer.default_weight = i == 1 ? .6f : .25f;
                if (human) layer.body_mask[1] = i == 1 ? 0x55555555u : 0xaaaaaaaau;
                else {
                    std::vector<uint32_t> mask{0};
                    for (int j = i-1; j < bones; j += 2) mask.push_back(hash(bone(j)));
                    std::sort(mask.begin(), mask.end());
                    layer.skeleton_mask = std::move(mask);
                }
            }
            auto& state = d->state_machines.emplace_back().states.emplace_back();
            state.name_hash = hash("Run");
            state.full_path_hash = hash("Layer.Run");
            state.blend_tree_index = {0};
            auto& nodes = state.blend_trees.emplace_back().nodes;
            if (multi && i != 1) {
                auto& mix = nodes.emplace_back();
                mix.type = anim::kBlend1D;
                mix.param_x = hash("Mix");
                mix.children = {1, 2};
                mix.thresholds = {0, 1};
                nodes.emplace_back().clip_index = 0;
            }
            nodes.emplace_back().clip_index = multi ? 1 : 0;
        }
        auto& states = d->state_machines[0].states;
        auto& transition = states[0].transitions.emplace_back();
        transition.conditions.push_back({anim::kIf, hash("Go")});
        transition.destination = 1;
        transition.fixed_duration = true;
        transition.duration = .15f;
        auto& next = states.emplace_back();
        next.name_hash = hash("Finish");
        next.full_path_hash = hash("Layer.Finish");
        next.blend_tree_index = {0};
        next.blend_trees.emplace_back().nodes.emplace_back().clip_index = 1;
        c->data = d;
        return c.get();
    }

    Scene(int count, bool event, bool paused = false) {
        auto& d = avatar.data;
        d.scale = 1.5f;
        d.tdof = true;
        d.human_pose.resize(bones);
        auto& axes = d.human.axes.emplace_back();
        axes.min = {-.8f, -.7f, -.6f};
        axes.max = {.9f, 1, 1.1f};
        for (int j = 0; j < bones; ++j) {
            (j < 25 ? d.body : j < 40 ? d.left : d.right).push_back(j);
            d.names.push_back(hash(bone(j)));
            d.human.nodes.push_back({j ? 0 : -1, 0});
        }
        auto* single = controller(false, false, event);
        auto* layered = controller(false, true);
        auto* humanoid = controller(true, true);
        auto* travel = controller(false, false, false, true);
        if (paused) {
            auto data = std::make_shared<anim::ControllerData>(*humanoid->data);
            data->layers[0].ik_pass = false;
            humanoid->data = data;
        }
        for (int i = 0; i < count; ++i) {
            auto& actor = group.emplace_back();
            auto* go = object("Actor");
            auto* root = go->transform();
            actor.transforms.push_back(root);
            const bool human = i % 3 == 2;
            for (int j = 0; j < bones; ++j)
                actor.transforms.push_back(object(bone(j), human && j ? actor.transforms[1] : root)->transform());
            actor.renderer = new render::SpriteRenderer();
            go->add_component(actor.renderer);
            auto* a = actor.a = new Animator();
            go->add_component(a);
            a->controller = (!paused && i == 7) ? travel : human ? humanoid : i % 3 ? layered : single;
            if (human) a->set_avatar(&avatar);
            a->apply_root_motion = !paused && i % 3 != 0;
            a->fire_events = event && !i;
            a->speed = 1 + i * .075f;
            a->ensure_initialized();
        }
    }

    ~Scene() {
        for (auto& actor : group) if (actor.a) player::destroy_immediate(actor.a->game_object);
        flush_graveyard();
    }

    void snapshot(std::vector<unsigned char>& result) {
        auto append = [&](const auto& value) {
            const auto* p = reinterpret_cast<const unsigned char*>(&value);
            result.insert(result.end(), p, p + sizeof(value));
        };
        append(observed);
        for (auto& actor : group) {
            auto* a = actor.a;
            if (!a) continue;
            for (auto* t : actor.transforms) {
                append(t->local_position);
                append(t->local_rotation);
                append(t->local_scale);
            }
            append(actor.renderer->sprite == &sprites[0] ? 1 : actor.renderer->sprite == &sprites[1] ? 2 : 0);
            if (!a->runtime) continue;
            for (const auto& m : a->runtime->machines) {
                append(m.cur.time);
                append(m.cur.state);
                append(m.in_transition);
                append(m.progress);
            }
            for (auto v : a->runtime->bval) append(v);
            for (float v : a->runtime->fval) append(v);
            append(a->runtime->delta_position);
            append(a->runtime->delta_rotation);
            if (a->human) {
                append(a->human->values);
                append(a->human->present);
                append(a->human->translated);
                for (const auto& goal : a->human->goals) {
                    append(goal.position);
                    append(goal.rotation);
                }
            }
        }
    }
};

Scene* current = nullptr;
void mutate(GameObject*, const anim::Event&) {
    if (current->mutated) return;
    current->mutated = true;
    auto& group = current->group;
    check(group[4].a->runtime->machines[0].cur.time == 0, "later animator still at frame start");
    player::destroy_immediate(group[3].a->game_object);
    group[3].a = nullptr;
    anim::set_float(group[4].a, hash("Mix"), .85f);
    anim::set_trigger(group[6].a, hash("Go"), true);
    anim::set_controller(group[8].a, group[0].a->controller);
    player::set_behaviour_enabled(group[5].a, false);
    anim::update_one(group[7].a, .1f);
    flush_graveyard();
}

std::vector<unsigned char> run(bool parallel, bool event) {
    anim::set_parallel_anim_for_test(parallel);
    check(anim::parallel_anim_enabled() == parallel, "parallel override");
    Scene scene(actors, event);
    // Bind and map rigs before measuring dispatch. First-time binding runs serially.
    anim::update(0, 0, 1);
    for (const auto& c : scene.clips) c->data->seg_cursor.reset();
    current = &scene;
    anim::set_event_observer_for_test(mutate);
    std::vector<unsigned char> result;
    for (int i = 0; i < (event ? 4 : 40); ++i) {
        if (i == 7) {
            for (auto& actor : scene.group) anim::set_trigger(actor.a, hash("Go"), true);
        }
        if (i == 16) {
            for (int j = 0; j < actors; ++j) {
                auto* a = scene.group[j].a;
                a->update_mode = j < 6 ? 1 : j % 2 ? 2 : 0;
                anim::update_mode_changed(a);
            }
        }
        if (i >= 16) {
            anim::update_fixed(dt, .5f);
            if (i == 16) check(anim::parallel_anim_jobs_for_test() == (parallel ? 6 : 0), "fixed batch");
        }
        // Curve-written parameters invalidate the previous multi-layer cache once.
        const float delta = (i == 14 || i == 15) ? 0 : dt;
        anim::update(delta, 2 * delta, .5f);
        if (!i) {
            check(anim::parallel_anim_jobs_for_test() == (parallel ? actors : 0), "expected worker dispatch count");
            const size_t commits = parallel ? (event ? 1 : actors) : 0;
            check(anim::parallel_anim_commits_for_test() == commits, "expected worker results committed");
            if (parallel && !event) {
                for (const auto& c : scene.clips)
                    check(!c->data->seg_cursor.clip, "workers never use a shared reference cursor");
            }
            check(scene.group[0].renderer->sprite == &scene.sprites[0], "PPtr result");
            check(scene.group[2].a->human && scene.group[2].a->human->joints[54].transform, "human rig bound");
            check(scene.group[2].a->runtime->delta_position.x != 0, "human motion sampled");
            check(scene.group[1].a->runtime->delta_position.x != 0, "generic motion sampled");
            check(scene.group[7].a->runtime->delta_position.x != 0 &&
                  scene.group[7].a->runtime->delta_rotation.y != 0, "generic MotionT and MotionQ sampled");
            if (event) {
                check(scene.mutated && !scene.group[5].a->enabled, "destruction and disable callback");
                check(anim::get_float(scene.group[4].a, hash("Mix")) == .85f, "updated blend parameter");
            }
        }
        if (parallel && event && i == 1)
            check(anim::parallel_anim_jobs_for_test() == 0, "stop speculation after the previous callback");
        if (parallel && event && i == 2)
            check(anim::parallel_anim_jobs_for_test() > 0, "resume speculation after a callback-free pass");
        if (i == 6) {
            const auto& cursors = scene.group[10].a->runtime->clip_cursors;
            check(!cursors.empty() && !cursors[0].chunks.empty() && cursors[0].chunks[0].valid_lo >= .35f,
                  "additive reference preserves playback cursor");
        }
        if (i == 7) {
            check(scene.group[0].a->runtime->machines[0].in_transition, "transition started");
            check(!anim::get_bool(scene.group[0].a, hash("Go")), "trigger consumed");
        }
        if (i == 15) check(anim::parallel_anim_jobs_for_test() == 0, "stationary pose skips dispatch");
        scene.snapshot(result);
    }
    anim::set_event_observer_for_test(nullptr);
    current = nullptr;
    return result;
}

void observe_later_animator(GameObject* go, const anim::Event&) {
    check(go == current->group[0].a->game_object, "first Animator fires event");
    current->mutated = true;
    auto& target = current->group[4];
    auto* a = target.a;
    switch (current->scenario) {
    case Scenario::Trigger:
        check(anim::get_bool(a, hash("Go")), "trigger still armed during callback");
        anim::set_float(a, hash("Mix"), .9f);
        break;
    case Scenario::Prebind:
        check(a->runtime->prebound_only && a->runtime->revalidate, "prebind still pending");
        target.transforms.push_back(object(bone(0), target.transforms[0])->transform());
        break;
    case Scenario::Parameter:
        // Undo the override before the Animator sees it. Output must retain its last sample.
        a->controller->overrides.clear();
        current->observed = anim::get_float(a, hash("Output"));
        break;
    case Scenario::LateClip:
        check(a->runtime->clip_slots.empty(), "late clip still unbound during callback");
        break;
    case Scenario::Rig:
        player::set_behaviour_enabled(a, false);
        check(!target.transforms.back()->anim_bound, "disabled rig never registers new bone");
        break;
    }
}

std::vector<unsigned char> callback_frames(bool parallel, Scenario scenario) {
    anim::set_parallel_anim_for_test(parallel);
    Scene scene(9, true);
    current = &scene;
    auto& target = scene.group[4];
    auto* a = target.a;
    if (scenario == Scenario::Prebind || scenario == Scenario::Rig)
        target.transforms[1]->game_object->name = "Missing";
    if (scenario == Scenario::Rig) {
        anim::set_controller(a, scene.group[2].a->controller);
        a->set_avatar(&scene.avatar);
    }
    if (scenario == Scenario::Trigger) {
        // Different child lengths make a stale length visible in normalized time too.
        a->controller->clips[1]->length = 2;
        anim::set_float(a, hash("Mix"), .2f);
    }
    for (auto& actor : scene.group)
        if (actor.a != a || scenario != Scenario::Prebind) anim::update_one(actor.a, actor.a == a ? dt : 0);

    if (scenario == Scenario::Parameter || scenario == Scenario::LateClip) {
        auto* base = a->controller;
        auto& ctrl = scene.controllers.emplace_back(
            std::make_unique<RuntimeAnimatorController>(ClassID::AnimatorOverrideController));
        ctrl->base_controller = base;
        if (scenario == Scenario::Parameter) {
            auto& gap = scene.clips.emplace_back(std::make_unique<AnimationClip>());
            gap->data = std::make_shared<anim::ClipData>();
            gap->length = 1;
            for (auto* clip : base->clips) ctrl->overrides.set_override(clip, gap.get());
        } else {
            ctrl->overrides.set_override(base->clips[0], scene.make_clip(false, 1, false));
        }
        anim::set_controller(a, ctrl.get());
    }
    if (scenario == Scenario::Trigger) {
        check(a->runtime->layer_len_cache[0].slot[0].bt_leaves_valid, "blend tree warmed");
        anim::set_trigger(a, hash("Go"), true);
    }
    if (scenario == Scenario::Rig)
        target.transforms.push_back(object(bone(0), target.transforms[0])->transform());

    scene.scenario = scenario;
    anim::set_event_observer_for_test(observe_later_animator);
    std::vector<unsigned char> result;
    anim::update(dt, dt, 1);
    anim::set_event_observer_for_test(nullptr);
    check(scene.mutated, "earlier callback ran");
    if (parallel) check(anim::parallel_anim_jobs_for_test() >= 4, "callback runs in a dispatched batch");
    if (scenario == Scenario::Trigger)
        check(a->runtime->machines[0].in_transition && !anim::get_bool(a, hash("Go")), "transition took trigger");
    if (scenario == Scenario::Prebind) check(target.transforms.back()->anim_bound, "new child bound this frame");
    if (scenario == Scenario::Parameter) check(scene.observed != 0, "curve value survives transient override");
    if (scenario == Scenario::LateClip) check(!a->runtime->clip_slots.empty(), "late clip bound at serial turn");
    scene.snapshot(result);
    anim::update(dt, dt, 1);
    scene.snapshot(result);
    current = nullptr;
    return result;
}

void test_paused(bool parallel) {
    anim::set_parallel_anim_for_test(parallel);
    Scene scene(16, false, true);
    auto tick = [] {
        anim::reset_skip_write_stats();
        anim::update(0, dt, 0);
        return anim::skip_write_stats().paused_animators;
    };
    auto& actor = scene.group[1];
    auto* a = actor.a;
    auto* human = scene.group[2].a;
    check(tick() == 0 && a->runtime->written_valid && human->human && human->human->has_pose,
          "first paused frame commits all actors");
    tick();
    std::vector<unsigned char> before, after;
    scene.snapshot(before);
    check(tick() == 16 && !anim::parallel_anim_jobs_for_test(), "settled zero step skips all 16 actors");
    scene.snapshot(after);
    check(before == after, "paused pose retained bit for bit");
    a->update_mode = 2;
    const float t = a->runtime->machines[0].cur.time;
    tick();
    check(a->runtime->machines[0].cur.time > t && human->runtime->machines[0].cur.time == 0,
          "unscaled time advances independently");
    a->speed = 0;
    tick();
    check(tick() == 16, "zero speed skips a settled unscaled animator");
    a->update_mode = 0;
    a->speed = 1;

    auto* joint = actor.transforms[1];
    const auto rot = joint->local_rotation;
    joint->set_local_rotation({0, 1, 0, 0});
    check(tick() < 16 && std::memcmp(&rot, &joint->local_rotation, sizeof rot) == 0,
          "external transform edit restored while paused");
    auto* hip = scene.group[2].transforms[1];
    const auto hip_pos = hip->local_position;
    hip->set_local_position({100, 100, 100});
    tick();
    check(std::memcmp(&hip_pos, &hip->local_position, sizeof hip_pos) == 0, "external humanoid edit restored");
    const auto old_mix = anim::get_float(a, hash("Output"));
    anim::set_float(a, hash("Mix"), .8f);
    check(tick() < 16 && anim::get_float(a, hash("Output")) != old_mix, "parameter invalidates paused blend");
    tick();
    anim::set_layer_weight(a, 1, .2f);
    check(tick() < 16, "layer change invalidates paused blend");
    tick();
    anim::play(a, hash("Run"), 0, .5f, false);
    check(tick() < 16 && a->runtime->machines[0].cur.time == .5f, "paused Play samples entry");
    tick();
    anim::set_trigger(a, hash("Go"), true);
    tick();
    check(anim::is_in_transition(a, 0) && !anim::get_bool(a, hash("Go")) && tick() < 16,
          "paused trigger enters transition and keeps stepping");
    anim::rebind(a);
    check(tick() < 16 && a->runtime->written_valid && !anim::is_in_transition(a, 0), "rebind forces first commit");
    tick();
    anim::cross_fade(a, hash("Finish"), .25f, 0, 0, .5f, false);
    check(tick() < 16 && anim::is_in_transition(a, 0), "explicit crossfade invalidates paused state");
    anim::rebind(a);
    tick();
    tick();
    auto* solo = scene.group[0].a;
    anim::set_controller(solo, a->controller);
    check(tick() < 16 && solo->runtime->data == a->controller->data, "controller swap forces evaluation");
    human->set_avatar(nullptr);
    check(tick() < 16 && !human->human, "avatar removal invalidates paused rig");
    human->set_avatar(&scene.avatar);
    check(tick() < 16 && human->human && human->human->has_pose, "avatar remaps at zero delta");
    tick();
    a->runtime->has_on_animator_move = true;
    a->runtime->root_motion = true;
    check(tick() < 16 && !a->runtime->paused.valid, "OnAnimatorMove stays on callback path");
    auto with_ik = std::make_shared<anim::ControllerData>(*human->controller->data);
    with_ik->layers[0].ik_pass = true;
    human->controller->data = with_ik;
    tick();
    tick();
    check(!human->runtime->paused.valid, "IK pass never bypasses OnAnimatorIK");
}

void test_paused_material_override() {
    render::Material mat;
    const auto fade = render::property_id("_Fade");
    mat.props.set_float(fade, .1f);
    Scene scene(1, false, true);
    auto& actor = scene.group.front();
    actor.renderer->push_shared_material(&mat);
    auto* a = actor.a;
    auto* base = a->controller;
    auto data = std::make_shared<anim::ClipData>();
    data->bindings.push_back({0, (8u << 28) | (hash("_Fade") & 0x0fffffffu),
                              int(ClassID::SpriteRenderer), anim::kCustomRendererMaterial});
    data->constants = {.6f};
    auto& clip = scene.clips.emplace_back(std::make_unique<AnimationClip>());
    clip->data = data;
    clip->length = 1;
    auto& swap = scene.controllers.emplace_back(
        std::make_unique<RuntimeAnimatorController>(ClassID::AnimatorOverrideController));
    swap->base_controller = base;
    swap->overrides.set_override(base->clips[0], clip.get());

    auto tick = [] {
        anim::reset_skip_write_stats();
        anim::update(0, dt, 0);
        return anim::skip_write_stats().paused_animators;
    };
    tick();
    tick();
    check(tick() == 1, "base pose settles before material override");
    anim::set_controller(a, swap.get());
    tick();
    const auto* block = actor.renderer->property_block_if_any();
    const auto* value = block ? block->find(fade) : nullptr;
    check(value && value->as_float() == .6f, "override binds and writes material at zero step");
    anim::set_controller(a, base);
    tick();
    tick();
    const auto& rt = *a->runtime;
    check(rt.compiled_plan && !rt.compiled_plan->has_material_bindings &&
              (rt.skippable_domain_mask & (1u << uint8_t(AnimWriteDomain::Material))),
          "lazy material slot survives return to base outside the compiled plan");
    check(tick() == 0 && !rt.paused.valid, "live override material slot keeps paused skip disarmed");
}

void test_paused_avatar_scale_mutation() {
    auto run_scale = [](bool parallel, bool mutate_after_pause) {
        anim::set_parallel_anim_for_test(parallel);
        Scene scene(16, false, true);
        if (!mutate_after_pause) scene.avatar.data.scale = 2.5f;
        auto tick = [] {
            anim::reset_skip_write_stats();
            anim::update(0, dt, 0);
            return anim::skip_write_stats().paused_animators;
        };
        tick();
        tick();
        check(tick() == 16, "actors settle before paused AvatarData scale edit");
        if (mutate_after_pause) {
            auto* hip = scene.group[2].transforms[1];
            const auto before_hip = hip->local_position;
            scene.avatar.data.scale = 2.5f;
            const uint64_t skipped = tick();
            check(skipped < 16, "in-place AvatarData scale edit invalidates paused humanoid actors");
            check(std::memcmp(&before_hip, &hip->local_position, sizeof before_hip) != 0,
                  "in-place AvatarData scale edit re-applies humanoid transforms while paused");
            check(tick() == 16, "re-applied humanoid pose re-arms paused skip");
        }
        std::vector<unsigned char> out;
        scene.snapshot(out);
        return out;
    };
    const auto fresh_serial = run_scale(false, false);
    const auto mutated_serial = run_scale(false, true);
    const auto mutated_parallel = run_scale(true, true);
    check(mutated_serial == fresh_serial, "paused AvatarData scale mutation matches fresh serial solve");
    check(mutated_parallel == fresh_serial, "paused AvatarData scale mutation matches serial in parallel mode");
}

void test_paused_callback() {
    Scene scene(8, true, true);
    current = &scene;
    anim::set_parallel_anim_for_test(1);
    anim::update(0, dt, 0);
    anim::update(0, dt, 0);
    auto* later = scene.group[4].a;
    check(later->runtime->paused.valid, "later animator settled before callback");
    scene.group[0].a->update_mode = 2;
    anim::set_event_observer_for_test([](GameObject*, const anim::Event&) {
        current->mutated = true;
        anim::play(current->group[4].a, hash("Finish"), 0, .7f, false);
    });
    anim::update(0, dt, 0);
    anim::set_event_observer_for_test(nullptr);
    check(scene.mutated && later->runtime->machines[0].cur.time == .7f &&
          !later->runtime->machines[0].cur.hold_entry, "earlier callback invalidates speculative pause hit");
    current = nullptr;
}

void benchmark_paused() {
    for (bool parallel : {false, true}) {
        Scene scene(16, false, true);
        anim::set_parallel_anim_for_test(parallel);
        for (int i = 0; i < 30; ++i) anim::update(i < 10 ? dt : 0, dt, 0);
        double samples[9];
        for (auto& sample : samples) {
            auto start = std::chrono::steady_clock::now();
            for (int i = 0; i < 1000; ++i) anim::update(0, dt, 0);
            sample = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count() / 1000;
        }
        std::sort(std::begin(samples), std::end(samples));
        std::printf("%s 16 paused actors median %.2f us/frame\n", parallel ? "parallel" : "serial", samples[4]);
    }
}

void benchmark() {
    for (bool parallel : {false, true}) {
        Scene scene(actors, false);
        anim::set_parallel_anim_for_test(parallel);
        for (int i = 0; i < 30; ++i) anim::update(dt, dt, 1);
        double samples[7];
        for (auto& sample : samples) {
            auto start = std::chrono::steady_clock::now();
            for (int i = 0; i < 120; ++i) anim::update(dt, dt, 1);
            sample = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count() / 120;
        }
        std::sort(std::begin(samples), std::end(samples));
        std::printf("%s %d actors median %.2f us/frame (%zu dispatched)\n",
                    parallel ? "parallel" : "serial", actors, samples[3], anim::parallel_anim_jobs_for_test());
    }
}
}  // namespace

RADICAL_TEST_MAIN(int argc, char** argv) {
    const bool environment = anim::parallel_anim_enabled();
    if (!FrameWorkers::available()) return 77;
    anim::set_parallel_anim_for_test(1);
    {
        Scene small(1, false);
        anim::update(dt, dt, 1);
        check(anim::parallel_anim_jobs_for_test() == 0, "single actor stays serial");
    }
    {
        Scene pair(2, false);
        anim::update(0, 0, 1);
        anim::update(dt, dt, 1);
        check(anim::parallel_anim_jobs_for_test() == 2, "two eligible actors dispatch in parallel");
    }
    {
        Scene mixed(4, false);
        anim::update(0, 0, 1);
        for (int i = 0; i < 3; ++i) mixed.group[i].a->culling_mode = 2;
        anim::update(dt, dt, 1);
        check(anim::parallel_anim_jobs_for_test() == 0, "one eligible out of four stays serial");
    }
    for (bool parallel : {false, true}) test_paused(parallel);
    test_paused_material_override();
    test_paused_avatar_scale_mutation();
    test_paused_callback();
    for (bool event : {false, true}) {
        const auto reference = run(false, event);
        const auto result = run(true, event);
        if (result != reference) {
            auto i = std::mismatch(reference.begin(), reference.end(), result.begin(), result.end()).first;
            std::printf("size %zu %zu first difference %zu\n", reference.size(), result.size(), size_t(i-reference.begin()));
        }
        check(reference == result, event ? "callback mutation parity" : "mixed pose bit parity");
    }
    auto compare = [](Scenario scenario, const char* name) {
        const auto reference = callback_frames(false, scenario);
        const auto result = callback_frames(true, scenario);
        check(reference == result, name);
    };
    compare(Scenario::Trigger, "trigger rollback blend parity on callback and following frame");
    compare(Scenario::Prebind, "new child binding parity");
    compare(Scenario::Parameter, "override parameter read parity");
    compare(Scenario::LateClip, "late clip binding parity");
    compare(Scenario::Rig, "disabled rig parity");
#if defined(__cpp_exceptions)
    {
        Scene scene(9, true);
        anim::update(0, 0, 1);
        struct Interrupted {};
        anim::set_event_observer_for_test([](GameObject*, const anim::Event&) { throw Interrupted{}; });
        bool interrupted = false;
        try {
            anim::update(dt, dt, 1);
        } catch (const Interrupted&) {
            interrupted = true;
        }
        anim::set_event_observer_for_test(nullptr);
        check(interrupted && scene.group[4].a->runtime.use_count() == 1, "interrupted frame releases runtimes");
        anim::update(dt, dt, 1);
        check(anim::parallel_anim_jobs_for_test() > 0, "dispatch resumes after interrupted frame");
    }
#endif

    // Regression test 1: pose_root cache stability + reparent/rename invalidation +
    // worker humanoid body solve bit-exact parity (multi-level chain with intermediate unmapped bone,
    // both eps == 0 and eps == 1e-5, plus anim_shared fallback).
    {
        auto run_nested_human = [](bool parallel, float eps, bool mark_shared) -> std::vector<unsigned char> {
            anim::set_parallel_anim_for_test(parallel);
            anim::set_write_eps_for_test(eps);
            Avatar av;
            auto& d = av.data;
            d.scale = 1.25f;
            d.tdof = true;
            // Skeleton layout: node 0 = empty model root (id=0), node 1..55 = Joint0..Joint54 (parent of hips = 0).
            d.skeleton.nodes.push_back({-1, -1});
            d.skeleton.ids.push_back(0);
            d.names.push_back(hash("ModelRoot"));
            d.human_pose.resize(bones);
            auto& axes = d.human.axes.emplace_back();
            axes.min = {-.7f, -.6f, -.5f};
            axes.max = {.8f, .9f, 1.0f};
            for (int j = 0; j < bones; ++j) {
                (j < 25 ? d.body : j < 40 ? d.left : d.right).push_back(j);
                d.to_avatar.push_back(j + 1);
                d.skeleton.nodes.push_back({j == 0 ? 0 : 1, -1});
                d.skeleton.ids.push_back(hash(j == 0 ? bone(0) : (bone(0) + "/" + bone(j))));
                d.names.push_back(hash(bone(j)));
                d.human.nodes.push_back({j ? 0 : -1, 0});
                d.human_pose[j].t = {0.05f * (j % 5), 0.1f + 0.02f * j, -0.03f * (j % 3)};
            }
            d.mass.assign(25, 1.0f / 25.0f);

            auto clip = std::make_unique<AnimationClip>();
            {
                auto cd = std::make_shared<anim::ClipData>();
                cd->loop_time = true;
                cd->stop = 1.f;
                cd->seg_begin.push_back(0);
                for (uint32_t attr = 0; attr < anim::HumanRig::channels; ++attr) {
                    anim::Binding b{0, attr, int(ClassID::Animator), anim::kCustomAnimatorMuscle};
                    b.first_curve = cd->streamed_count;
                    cd->bindings.push_back(b);
                    const float start = anim::human_default(attr) + 0.02f * (attr % 17);
                    // Hold Spine TDOF (attr 137..139, translated_joints[0]==7) constant so injecting NaN
                    // into X alone isolates the !vec3_within_eps vs > eps NaN branch with Y/Z unchanged.
                    const bool hold_spine_tdof = (attr >= 137 && attr < 140);
                    const float slope = (hold_spine_tdof || attr % 4 == 0) ? 0.0f : ((attr % 2) ? 0.35f : -0.25f);
                    cd->segs.push_back({0.f, hold_spine_tdof ? 0.f : 0.01f, hold_spine_tdof ? 0.f : -0.01f, slope, start});
                    cd->seg_begin.push_back(uint32_t(cd->segs.size()));
                    ++cd->streamed_count;
                }
                cd->continuous_streamed_count = cd->streamed_count;
                clip->data = cd;
                clip->length = 1.f;
                clip->loop_time = true;
            }
            RuntimeAnimatorController ctrl(ClassID::AnimatorController);
            ctrl.clips = {clip.get()};
            {
                auto cd = std::make_shared<anim::ControllerData>();
                cd->layers.emplace_back().state_machine = 0;
                auto& st = cd->state_machines.emplace_back().states.emplace_back();
                st.name_hash = hash("Walk");
                st.full_path_hash = hash("Base.Walk");
                st.blend_tree_index = {0};
                st.blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                ctrl.data = cd;
            }

            std::vector<GameObject*> roots;
            std::vector<Transform*> tracked;
            std::vector<Transform*> model_roots;
            std::vector<Transform*> hips_list;
            std::vector<Transform*> inter_list;
            for (int k = 0; k < 4; ++k) {
                auto* go = object("NestedHuman_" + std::to_string(k));
                roots.push_back(go);
                auto* model = object("ModelRoot", go->transform());
                model->transform()->set_local_position({0.5f * k, 0.2f, -0.3f});
                model->transform()->set_local_rotation({0.f, 0.38268343f, 0.f, 0.92387953f});
                model_roots.push_back(model->transform());
                auto* hips_go = object(bone(0), model->transform());
                hips_go->transform()->local_scale = {1.1f, 0.95f, 1.05f};
                hips_go->transform()->mark_transform_changed();
                hips_list.push_back(hips_go->transform());
                // Insert an unmapped intermediate transform between hips and spine/limb bones.
                auto* inter_go = object("UnmappedSpacer", hips_go->transform());
                inter_go->transform()->set_local_position({0.02f, 0.15f, -0.01f});
                inter_go->transform()->set_local_rotation({0.05f, 0.f, 0.f, 0.9987492f});
                inter_go->transform()->local_scale = {1.0f, 1.02f, 0.98f};
                inter_go->transform()->mark_transform_changed();
                inter_list.push_back(inter_go->transform());
                tracked.push_back(hips_go->transform());
                for (int j = 1; j < bones; ++j) {
                    Transform* parent = (j == 1 || j == 2 || j == 7) ? inter_go->transform()
                                      : (j == 8) ? tracked[tracked.size() - 1]
                                      : (j == 13 || j == 14) ? inter_go->transform()
                                      : hips_go->transform();
                    auto* bgo = object(bone(j), parent);
                    bgo->transform()->set_local_position({0.1f * ((j % 3) - 1), 0.12f * (j % 4), 0.05f * (j % 2)});
                    tracked.push_back(bgo->transform());
                }
                auto* a = new Animator();
                a->controller = &ctrl;
                a->set_avatar(&av);
                a->culling_mode = 0;
                a->speed = 1.f + 0.1f * k;
                go->add_component(a);
            }

            // Warm-up bind frame.
            anim::update(0.f, 0.f, 1.f);
            if (mark_shared) inter_list[0]->anim_shared = true;

            std::vector<unsigned char> out;
            auto snap = [&]() {
                for (Transform* t : tracked) {
                    const auto* p = reinterpret_cast<const unsigned char*>(&t->local_position);
                    out.insert(out.end(), p, p + sizeof(t->local_position));
                    const auto* r = reinterpret_cast<const unsigned char*>(&t->local_rotation);
                    out.insert(out.end(), r, r + sizeof(t->local_rotation));
                }
            };

            const uint64_t pr_before = anim::human_pose_root_recomputes_for_test();
            const uint64_t bs_before = anim::human_worker_body_solves_for_test();
            for (int f = 0; f < 6; ++f) {
                anim::update(dt, dt, 1.f);
                snap();
            }
            const uint64_t pr_steady = anim::human_pose_root_recomputes_for_test();
            const uint64_t bs_steady = anim::human_worker_body_solves_for_test();
            check(pr_steady == pr_before, "pose_root cache has 0 recomputes across steady frames");
            if (parallel) {
                const uint64_t expected_solves = mark_shared ? 18 : 24;  // 3 or 4 unshared rigs x 6 frames
                check(bs_steady - bs_before == expected_solves,
                      "worker humanoid body solve hits on unshared rigs and falls back on anim_shared");
            }

            // Rename Joint0 (hips) and reparent hips directly under Animator root to verify invalidation.
            const uint64_t pr_pre_mut = anim::human_pose_root_recomputes_for_test();
            hips_list[0]->game_object->name = "RenamedHips";
            anim::update(dt, dt, 1.f);
            snap();
            check(anim::human_pose_root_recomputes_for_test() > pr_pre_mut,
                  "pose_root cache invalidates immediately on rename");

            const uint64_t pr_pre_reparent = anim::human_pose_root_recomputes_for_test();
            hips_list[1]->set_parent(roots[1]->transform(), false);
            anim::update(dt, dt, 1.f);
            snap();
            check(anim::human_pose_root_recomputes_for_test() > pr_pre_reparent,
                  "pose_root cache invalidates immediately on reparent");

            // NaN bone local_position.x parity on an intact rig (actor 2) with Y and Z held constant:
            // attr 137..139 have 0 slope, so cur.y==next.y and cur.z==next.z; only X is NaN.
            // A naive `fabs(cur.x - next.x) > eps` would evaluate false and poison hips with NaN.
            Transform* nan_bone = tracked[2 * bones + 7];
            const Vector3 before_nan = nan_bone->local_position;
            nan_bone->local_position = {std::numeric_limits<float>::quiet_NaN(), before_nan.y, before_nan.z};
            nan_bone->mark_transform_changed();
            anim::update(dt, dt, 1.f);
            snap();
            check(std::isfinite(nan_bone->local_position.x) && std::isfinite(hips_list[2]->local_position.x),
                  "worker body solve + serial overwrite NaN-X (constant Y/Z) TDOF identically without NaN hips");

            for (GameObject* go : roots) player::destroy_immediate(go);
            flush_graveyard();
            anim::set_write_eps_for_test(-1.f);
            return out;
        };

        for (float eps : {0.0f, 1e-5f}) {
            for (bool shared : {false, true}) {
                const auto ser = run_nested_human(false, eps, shared);
                const auto par = run_nested_human(true, eps, shared);
                check(ser == par, "nested humanoid worker body solve + pose_root cache is bit-exact vs serial");
            }
        }
    }

    // Regression test 1b: deep (>32 hops) & cyclic AvatarData pose_root invalidation,
    // in-place AvatarData tdof/mass mutation (between frames & mid-pass callback), and aliased joint mapping.
    {
        // (a) Deep (>32 hops) in-place AvatarData edit + cyclic AvatarData skeleton guard.
        {
            auto run_deep_pose_root = [](bool parallel, bool make_cycle) -> std::vector<unsigned char> {
                anim::set_parallel_anim_for_test(parallel);
                anim::set_write_eps_for_test(0.0f);
                const int depth = make_cycle ? 6 : 38;  // non-cycle strictly > 32; cycle > max_steps (3)
                Avatar av;
                auto& d = av.data;
                d.scale = 1.0f;
                if (make_cycle) {
                    // Keep d.skeleton.nodes tiny (size 3) so walking 6 Transform ancestors genuinely hits
                    // `++steps > max_steps` (step 4 > 3 -> avatar_pose_root_sig returns 0) on every frame.
                    for (int k = 0; k < 3; ++k) {
                        d.skeleton.nodes.push_back({k == 0 ? -1 : k - 1, -1});
                        d.skeleton.ids.push_back(k == 0 ? 0u : hash("Anc" + std::to_string(k)));
                        d.names.push_back(hash(k == 2 ? bone(0) : ("Anc" + std::to_string(k))));
                    }
                } else {
                    // Skeleton nodes 0..depth: node 0 is empty root (id=0, parent=-1), node k has parent k-1,
                    // node depth is Joint0 (hips).
                    for (int k = 0; k <= depth; ++k) {
                        d.skeleton.nodes.push_back({k == 0 ? -1 : k - 1, -1});
                        d.skeleton.ids.push_back(k == 0 ? 0u : hash("Anc" + std::to_string(k)));
                        d.names.push_back(hash(k == depth ? bone(0) : ("Anc" + std::to_string(k))));
                    }
                }
                d.human_pose.resize(bones);
                auto& axes = d.human.axes.emplace_back();
                axes.min = {-.7f, -.6f, -.5f};
                axes.max = {.8f, .9f, 1.0f};
                for (int j = 0; j < bones; ++j) {
                    (j < 25 ? d.body : j < 40 ? d.left : d.right).push_back(j);
                    if (make_cycle) {
                        d.to_avatar.push_back(j == 0 ? 2 : 0);
                    } else {
                        d.to_avatar.push_back(j == 0 ? depth : (depth + j));
                        if (j > 0) {
                            d.skeleton.nodes.push_back({depth, -1});
                            d.skeleton.ids.push_back(hash(bone(j)));
                            d.names.push_back(hash(bone(j)));
                        }
                    }
                    d.human.nodes.push_back({j ? 0 : -1, 0});
                    d.human_pose[j].t = {0.f, 0.1f * (j % 4), 0.f};
                }
                d.mass.assign(25, 1.0f / 25.0f);

                auto clip = std::make_unique<AnimationClip>();
                {
                    auto cd = std::make_shared<anim::ClipData>();
                    cd->loop_time = true;
                    cd->stop = 1.f;
                    cd->seg_begin.push_back(0);
                    for (uint32_t attr = 7; attr < 14; ++attr) {
                        anim::Binding b{0, attr, int(ClassID::Animator), anim::kCustomAnimatorMuscle};
                        b.first_curve = cd->streamed_count;
                        cd->bindings.push_back(b);
                        cd->segs.push_back({0.f, 0.f, 0.f, 0.2f, anim::human_default(attr) + 0.1f});
                        cd->seg_begin.push_back(uint32_t(cd->segs.size()));
                        ++cd->streamed_count;
                    }
                    cd->continuous_streamed_count = cd->streamed_count;
                    clip->data = cd;
                    clip->length = 1.f;
                    clip->loop_time = true;
                }
                RuntimeAnimatorController ctrl(ClassID::AnimatorController);
                ctrl.clips = {clip.get()};
                {
                    auto cd = std::make_shared<anim::ControllerData>();
                    cd->layers.emplace_back().state_machine = 0;
                    auto& st = cd->state_machines.emplace_back().states.emplace_back();
                    st.name_hash = hash("Walk");
                    st.full_path_hash = hash("Base.Walk");
                    st.blend_tree_index = {0};
                    st.blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                    ctrl.data = cd;
                }

                std::vector<GameObject*> roots;
                std::vector<Transform*> hips_list;
                for (int i = 0; i < 4; ++i) {
                    auto* root = object("DeepRoot_" + std::to_string(i));
                    roots.push_back(root);
                    Transform* cur = root->transform();
                    for (int k = 0; k < depth; ++k) {
                        auto* anc = object("Anc" + std::to_string(k), cur);
                        if (k == 0) anc->transform()->set_local_position({2.0f, 0.0f, 0.0f});
                        cur = anc->transform();
                    }
                    auto* hips = object(bone(0), cur);
                    hips_list.push_back(hips->transform());
                    auto* a = new Animator();
                    a->controller = &ctrl;
                    a->set_avatar(&av);
                    a->culling_mode = 0;
                    root->add_component(a);
                }

                anim::update(0.f, 0.f, 1.f);
                anim::update(dt, dt, 1.f);

                const uint64_t pr_before = anim::human_pose_root_recomputes_for_test();
                if (make_cycle) {
                    // Introduce a 2-node cycle (1 <-> 2) in the 3-node skeleton while walking 6 ancestors:
                    // must hit `++steps > max_steps`, return 0, and recompute on EVERY consecutive frame.
                    d.skeleton.nodes[1].parent = 2;
                    d.skeleton.nodes[2].parent = 1;
                    anim::update(dt, dt, 1.f);
                    const uint64_t pr_cyc1 = anim::human_pose_root_recomputes_for_test();
                    anim::update(dt, dt, 1.f);
                    const uint64_t pr_cyc2 = anim::human_pose_root_recomputes_for_test();
                    check(pr_cyc1 >= pr_before + 4 && pr_cyc2 >= pr_cyc1 + 4,
                          "cyclic AvatarData hits cycle guard and recomputes pose_root across consecutive frames");
                } else {
                    // Edit entry at hop 38 (node 0, strictly beyond old 32-step cap).
                    d.skeleton.ids[0] = 12345u;
                    anim::update(dt, dt, 1.f);
                    check(anim::human_pose_root_recomputes_for_test() > pr_before,
                          "deep (>32) in-place AvatarData edit invalidates pose_root cache");
                }

                std::vector<unsigned char> out;
                for (Transform* h : hips_list) {
                    const auto* p = reinterpret_cast<const unsigned char*>(&h->local_position);
                    out.insert(out.end(), p, p + sizeof(h->local_position));
                }
                for (GameObject* go : roots) player::destroy_immediate(go);
                flush_graveyard();
                anim::set_write_eps_for_test(-1.f);
                return out;
            };

            for (bool cyc : {false, true}) {
                check(run_deep_pose_root(false, cyc) == run_deep_pose_root(true, cyc),
                      "deep/cyclic pose_root invalidation matches serial bit-for-bit");
            }
        }

        // (b) In-place AvatarData tdof/mass/scale/human_pose/twist edits (between frames AND mid-pass
        //     via earlier Animator callback, with root motion active) + aliased joint mapping.
        {
            static Avatar* s_midpass_avatar = nullptr;
            static int s_midpass_action = 0;  // 1: flip tdof, 2: mass, 3: scale, 4: human_pose, 5: twist
            anim::register_float_property(
                int(ClassID::SpriteRenderer), "m_AvatarMutProbe",
                [](Component*) -> float { return 0.0f; },
                [](Component*, float) {
                    if (!s_midpass_avatar) return;
                    auto& ad = s_midpass_avatar->data;
                    if (s_midpass_action == 1) {
                        ad.tdof = !ad.tdof;
                    } else if (s_midpass_action == 2) {
                        ad.mass[0] = 0.7f;
                        ad.mass[1] = 0.05f;
                    } else if (s_midpass_action == 3) {
                        ad.scale = 2.1f;
                    } else if (s_midpass_action == 4) {
                        ad.human_pose[7].t.x += 0.25f;
                        ad.human_pose[7].t.y += 0.12f;
                    } else if (s_midpass_action == 5) {
                        ad.arm_twist = 0.15f;
                        ad.upper_leg_twist = 0.85f;
                    }
                    s_midpass_action = 0;
                },
                /*pure=*/false);

            auto run_avatar_edge = [](bool parallel, float eps, bool aliased) -> std::vector<unsigned char> {
                anim::set_parallel_anim_for_test(parallel);
                anim::set_write_eps_for_test(eps);
                Avatar av;
                auto& d = av.data;
                d.scale = 1.15f;
                d.tdof = false;
                d.human_pose.resize(bones);
                auto& axes = d.human.axes.emplace_back();
                axes.min = {-.7f, -.6f, -.5f};
                axes.max = {.8f, .9f, 1.0f};
                for (int j = 0; j < bones; ++j) {
                    (j < 25 ? d.body : j < 40 ? d.left : d.right).push_back(j);
                    d.to_avatar.push_back(j);
                    d.skeleton.nodes.push_back({j ? 0 : -1, -1});
                    // When aliased, map bone 8 (Chest) to the exact same path/name as bone 7 (Spine)!
                    const int mapped_j = (aliased && j == 8) ? 7 : j;
                    d.skeleton.ids.push_back(hash(mapped_j == 0 ? bone(0) : (bone(0) + "/" + bone(mapped_j))));
                    d.names.push_back(hash(bone(mapped_j)));
                    d.human.nodes.push_back({j ? 0 : -1, 0});
                    d.human_pose[j].t = {0.04f * (j % 5), 0.15f + 0.02f * j, -0.02f * (j % 3)};
                }
                d.mass.assign(25, 1.0f / 25.0f);

                // Earlier Animator clip that triggers m_AvatarMutProbe.
                auto mut_clip = std::make_unique<AnimationClip>();
                {
                    auto cd = std::make_shared<anim::ClipData>();
                    cd->loop_time = true;
                    cd->stop = 1.f;
                    cd->seg_begin.push_back(0);
                    cd->bindings.push_back(
                        {0, hash("m_AvatarMutProbe"), int(ClassID::SpriteRenderer), 0, false, false, 1, 0});
                    cd->segs.push_back({0.f, 0.f, 0.f, 1.0f, 0.f});
                    cd->seg_begin.push_back(uint32_t(cd->segs.size()));
                    cd->streamed_count = 1;
                    cd->continuous_streamed_count = 1;
                    mut_clip->data = cd;
                    mut_clip->length = 1.f;
                    mut_clip->loop_time = true;
                }
                RuntimeAnimatorController mut_ctrl(ClassID::AnimatorController);
                mut_ctrl.clips = {mut_clip.get()};
                {
                    auto cd = std::make_shared<anim::ControllerData>();
                    cd->layers.emplace_back().state_machine = 0;
                    auto& st = cd->state_machines.emplace_back().states.emplace_back();
                    st.name_hash = hash("Mut");
                    st.full_path_hash = hash("Base.Mut");
                    st.blend_tree_index = {0};
                    st.blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                    mut_ctrl.data = cd;
                }

                auto hclip = std::make_unique<AnimationClip>();
                {
                    auto cd = std::make_shared<anim::ClipData>();
                    cd->loop_time = true;
                    cd->stop = 1.f;
                    cd->seg_begin.push_back(0);
                    for (uint32_t attr = 0; attr < anim::HumanRig::channels; ++attr) {
                        anim::Binding b{0, attr, int(ClassID::Animator), anim::kCustomAnimatorMuscle};
                        b.first_curve = cd->streamed_count;
                        cd->bindings.push_back(b);
                        const float start = anim::human_default(attr) + 0.03f * (attr % 11);
                        const float slope = (attr % 2) ? 0.30f : -0.22f;
                        cd->segs.push_back({0.f, 0.01f, -0.01f, slope, start});
                        cd->seg_begin.push_back(uint32_t(cd->segs.size()));
                        if (attr < 7) cd->motion_curves[attr] = int32_t(cd->streamed_count);
                        ++cd->streamed_count;
                    }
                    cd->continuous_streamed_count = cd->streamed_count;
                    hclip->data = cd;
                    hclip->length = 1.f;
                    hclip->loop_time = true;
                }
                RuntimeAnimatorController hctrl(ClassID::AnimatorController);
                hctrl.clips = {hclip.get()};
                {
                    auto cd = std::make_shared<anim::ControllerData>();
                    cd->layers.emplace_back().state_machine = 0;
                    auto& st = cd->state_machines.emplace_back().states.emplace_back();
                    st.name_hash = hash("Walk");
                    st.full_path_hash = hash("Base.Walk");
                    st.blend_tree_index = {0};
                    st.blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                    hctrl.data = cd;
                }

                std::vector<GameObject*> roots;
                // Earlier mutator actor.
                {
                    auto* go = object("AvatarMutator");
                    roots.push_back(go);
                    go->add_component(new render::SpriteRenderer());
                    auto* a = new Animator();
                    a->controller = &mut_ctrl;
                    a->culling_mode = 0;
                    go->add_component(a);
                }

                std::vector<Transform*> tracked;
                for (int k = 0; k < 3; ++k) {
                    auto* go = object("AvEdgeHuman_" + std::to_string(k));
                    roots.push_back(go);
                    tracked.push_back(go->transform());  // track root transform for scale-dependent root motion!
                    auto* hips = object(bone(0), go->transform());
                    tracked.push_back(hips->transform());
                    Transform* spine_t = nullptr;
                    for (int j = 1; j < bones; ++j) {
                        if (aliased && j == 8) continue;  // bone 8 aliases bone 7 (spine_t)
                        Transform* parent = (j == 8 && spine_t) ? spine_t : hips->transform();
                        auto* bgo = object(bone(j), parent);
                        bgo->transform()->set_local_position({0.1f * ((j % 3) - 1), 0.14f * (j % 4), 0.04f * (j % 2)});
                        if (j == 7) spine_t = bgo->transform();
                        tracked.push_back(bgo->transform());
                    }
                    auto* a = new Animator();
                    a->controller = &hctrl;
                    a->set_avatar(&av);
                    a->culling_mode = 0;
                    a->apply_root_motion = true;
                    a->speed = 1.f + 0.15f * k;
                    go->add_component(a);
                }

                s_midpass_avatar = &av;
                s_midpass_action = 0;
                anim::update(0.f, 0.f, 1.f);

                std::vector<uint64_t> prev_tv(tracked.size(), 0);
                for (size_t i = 0; i < tracked.size(); ++i) {
                    prev_tv[i] = tracked[i]->transform_version;
                    tracked[i]->set_has_changed(false);
                }
                std::vector<unsigned char> out;
                auto snap = [&]() {
                    for (size_t i = 0; i < tracked.size(); ++i) {
                        Transform* t = tracked[i];
                        const auto* p = reinterpret_cast<const unsigned char*>(&t->local_position);
                        out.insert(out.end(), p, p + sizeof(t->local_position));
                        const auto* r = reinterpret_cast<const unsigned char*>(&t->local_rotation);
                        out.insert(out.end(), r, r + sizeof(t->local_rotation));
                        out.push_back(t->transform_version != prev_tv[i] ? 1 : 0);
                        prev_tv[i] = t->transform_version;
                        out.push_back(t->has_changed() ? 1 : 0);
                        t->set_has_changed(false);
                    }
                };

                const uint64_t bs_before = anim::human_worker_body_solves_for_test();
                anim::update(dt, dt, 1.f);
                snap();
                (void)bs_before;

                // 1) In-place tdof enable between frames (forces build_body_chains rebuild).
                d.tdof = true;
                anim::update(dt, dt, 1.f);
                snap();

                auto run_midpass_mutation = [&](int action, const char* label) {
                    s_midpass_action = 0;
                    anim::update(dt, dt, 1.f);
                    snap();

                    s_midpass_action = action;
                    anim::update(dt, dt, 1.f);
                    snap();
                    if (parallel) {
                        check(anim::parallel_anim_jobs_for_test() == 4 &&
                                  anim::parallel_anim_commits_for_test() == 1,
                              label);
                    }
                };

                // 2) In-place tdof disable mid-pass (after gather/worker sample, before commit).
                run_midpass_mutation(1, "mid-pass tdof disable dispatches and rejects humanoid jobs");
                // 3) In-place mass edit mid-pass.
                run_midpass_mutation(2, "mid-pass mass edit dispatches and rejects humanoid jobs");
                // 4) In-place tdof re-enable mid-pass (worker sampled without tdof, serial applies with tdof).
                run_midpass_mutation(1, "mid-pass tdof re-enable dispatches and rejects humanoid jobs");
                // 5) In-place avatar.scale mutation mid-pass (affects worker root translation & TDOF).
                run_midpass_mutation(3, "mid-pass scale edit dispatches and rejects humanoid jobs");
                // 6) In-place human_pose rest translation mutation mid-pass (under tdof=true).
                run_midpass_mutation(4, "mid-pass human_pose edit dispatches and rejects humanoid jobs");
                // 7) In-place twist factor mutation mid-pass (arm_twist / upper_leg_twist).
                run_midpass_mutation(5, "mid-pass twist edit dispatches and rejects humanoid jobs");

                s_midpass_avatar = nullptr;
                s_midpass_action = 0;
                for (GameObject* go : roots) player::destroy_immediate(go);
                flush_graveyard();
                anim::set_write_eps_for_test(-1.f);
                return out;
            };

            for (float eps : {0.0f, 1e-5f}) {
                for (bool aliased : {false, true}) {
                    const auto ser = run_avatar_edge(false, eps, aliased);
                    const auto par = run_avatar_edge(true, eps, aliased);
                    check(ser == par,
                          "in-place AvatarData tdof/mass edits & aliased joint mapping match serial bit-for-bit");
                }
            }
        }

        // (c) Dedicated callback-free 4-humanoid aliased-joint & between-frame tdof test:
        // proves all 4 worker jobs genuinely commit (commits == 4) while aliased joint mapping
        // disables worker body solves (0 solves) and non-aliased mapping hits worker body solves (4 solves).
        {
            auto run_aliased_commits = [](bool parallel, float eps, bool aliased) -> std::vector<unsigned char> {
                anim::set_parallel_anim_for_test(parallel);
                anim::set_write_eps_for_test(eps);
                Avatar av;
                auto& d = av.data;
                d.scale = 1.15f;
                d.tdof = false;
                d.human_pose.resize(bones);
                auto& axes = d.human.axes.emplace_back();
                axes.min = {-.7f, -.6f, -.5f};
                axes.max = {.8f, .9f, 1.0f};
                for (int j = 0; j < bones; ++j) {
                    (j < 25 ? d.body : j < 40 ? d.left : d.right).push_back(j);
                    d.to_avatar.push_back(j);
                    d.skeleton.nodes.push_back({j ? 0 : -1, -1});
                    const int mapped_j = (aliased && j == 8) ? 7 : j;
                    d.skeleton.ids.push_back(hash(mapped_j == 0 ? bone(0) : (bone(0) + "/" + bone(mapped_j))));
                    d.names.push_back(hash(bone(mapped_j)));
                    d.human.nodes.push_back({j ? 0 : -1, 0});
                    d.human_pose[j].t = {0.04f * (j % 5), 0.15f + 0.02f * j, -0.02f * (j % 3)};
                }
                d.mass.assign(25, 1.0f / 25.0f);

                auto hclip = std::make_unique<AnimationClip>();
                {
                    auto cd = std::make_shared<anim::ClipData>();
                    cd->loop_time = true;
                    cd->stop = 1.f;
                    cd->seg_begin.push_back(0);
                    for (uint32_t attr = 0; attr < anim::HumanRig::channels; ++attr) {
                        anim::Binding b{0, attr, int(ClassID::Animator), anim::kCustomAnimatorMuscle};
                        b.first_curve = cd->streamed_count;
                        cd->bindings.push_back(b);
                        const float start = anim::human_default(attr) + 0.03f * (attr % 11);
                        const float slope = (attr % 2) ? 0.30f : -0.22f;
                        cd->segs.push_back({0.f, 0.01f, -0.01f, slope, start});
                        cd->seg_begin.push_back(uint32_t(cd->segs.size()));
                        ++cd->streamed_count;
                    }
                    cd->continuous_streamed_count = cd->streamed_count;
                    hclip->data = cd;
                    hclip->length = 1.f;
                    hclip->loop_time = true;
                }
                RuntimeAnimatorController hctrl(ClassID::AnimatorController);
                hctrl.clips = {hclip.get()};
                {
                    auto cd = std::make_shared<anim::ControllerData>();
                    cd->layers.emplace_back().state_machine = 0;
                    auto& st = cd->state_machines.emplace_back().states.emplace_back();
                    st.name_hash = hash("Walk");
                    st.full_path_hash = hash("Base.Walk");
                    st.blend_tree_index = {0};
                    st.blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                    hctrl.data = cd;
                }

                std::vector<GameObject*> roots;
                std::vector<Transform*> tracked;
                for (int k = 0; k < 4; ++k) {
                    auto* go = object("AliasHuman_" + std::to_string(k));
                    roots.push_back(go);
                    auto* hips = object(bone(0), go->transform());
                    tracked.push_back(hips->transform());
                    Transform* spine_t = nullptr;
                    for (int j = 1; j < bones; ++j) {
                        if (aliased && j == 8) continue;
                        Transform* parent = (j == 8 && spine_t) ? spine_t : hips->transform();
                        auto* bgo = object(bone(j), parent);
                        bgo->transform()->set_local_position({0.1f * ((j % 3) - 1), 0.14f * (j % 4), 0.04f * (j % 2)});
                        if (j == 7) spine_t = bgo->transform();
                        tracked.push_back(bgo->transform());
                    }
                    auto* a = new Animator();
                    a->controller = &hctrl;
                    a->set_avatar(&av);
                    a->culling_mode = 0;
                    a->speed = 1.f + 0.15f * k;
                    go->add_component(a);
                }

                anim::update(0.f, 0.f, 1.f);
                std::vector<unsigned char> out;
                auto snap = [&]() {
                    for (Transform* t : tracked) {
                        const auto* p = reinterpret_cast<const unsigned char*>(&t->local_position);
                        out.insert(out.end(), p, p + sizeof(t->local_position));
                        const auto* r = reinterpret_cast<const unsigned char*>(&t->local_rotation);
                        out.insert(out.end(), r, r + sizeof(t->local_rotation));
                    }
                };

                const uint64_t bs0 = anim::human_worker_body_solves_for_test();
                anim::update(dt, dt, 1.f);
                snap();
                if (parallel) {
                    check(anim::parallel_anim_jobs_for_test() == 4 &&
                              anim::parallel_anim_commits_for_test() == 4,
                          "callback-free 4-humanoid batch dispatches and commits all 4 jobs");
                    check(anim::human_worker_body_solves_for_test() - bs0 == (aliased ? 0u : 4u),
                          aliased ? "aliased joint mapping disables worker body solve even when all 4 jobs commit"
                                  : "non-aliased joint mapping runs worker body solve on all 4 committed jobs");
                }

                d.tdof = true;
                // Transition frame: human_rig() rebuilds body_chains for the new tdof metadata
                // (sample_job safely falls back to serial body solve on this single frame, bit-exact).
                anim::update(dt, dt, 1.f);
                snap();
                // Subsequent frame with rebuilt body_chains: all 4 worker jobs commit and non-aliased
                // rigs resume worker body solves with tdof=true while aliased rigs stay at 0.
                const uint64_t bs1 = anim::human_worker_body_solves_for_test();
                anim::update(dt, dt, 1.f);
                snap();
                if (parallel) {
                    check(anim::parallel_anim_commits_for_test() == 4,
                          "in-place tdof enable between frames commits all 4 worker jobs");
                    check(anim::human_worker_body_solves_for_test() - bs1 == (aliased ? 0u : 4u),
                          "between-frame tdof rebuild preserves worker body solve parity and alias guard");
                }

                for (GameObject* go : roots) player::destroy_immediate(go);
                flush_graveyard();
                anim::set_write_eps_for_test(-1.f);
                return out;
            };

            for (float eps : {0.0f, 1e-5f}) {
                for (bool aliased : {false, true}) {
                    const auto ser = run_aliased_commits(false, eps, aliased);
                    const auto par = run_aliased_commits(true, eps, aliased);
                    check(ser == par, "callback-free aliased-joint & tdof batch matches serial bit-for-bit");
                }
            }
        }
    }

    // Regression test 2: dirty_slots parity across unchanged+moving slots,
    // external Transform write + dt==0 stationary frame, mid-pass script write bail,
    // Write Defaults off, and zero-alloc FrameArena reuse across steady frames.
    {
        static Transform* s_bail_target = nullptr;
        static float s_bail_val = 0.0f;
        static bool s_bail_arm = false;
        anim::register_float_property(
            int(ClassID::SpriteRenderer), "m_DirtyBailProbe",
            [](Component*) -> float { return s_bail_val; },
            [](Component*, float v) {
                s_bail_val = v;
                if (s_bail_arm && s_bail_target) {
                    // Mutate a later bone that the worker skipped as unchanged!
                    s_bail_target->set_local_position({99.0f, 0.0f, 0.0f});
                }
            },
            /*pure=*/false);

        auto run_dirty_suite = [](bool parallel, bool wd_on, bool trigger_bail) -> std::vector<unsigned char> {
            anim::set_parallel_anim_for_test(parallel);
            anim::set_skip_unchanged_for_test(1);
            anim::set_write_eps_for_test(0.0f);
            anim::reset_skip_write_stats();

            auto clip = std::make_unique<AnimationClip>();
            {
                auto d = std::make_shared<anim::ClipData>();
                d->loop_time = true;
                d->stop = 1.f;
                d->seg_begin.push_back(0);
                // Slot 0: constant position on BoneConst (unchanged after frame 0).
                d->bindings.push_back({hash("BoneConst"), anim::kTransformPosition, 4, 0, false, false, 3, 0});
                for (int k = 0; k < 3; ++k) {
                    d->segs.push_back({0.f, 0.f, 0.f, 0.f, 1.0f + k});
                    d->seg_begin.push_back(uint32_t(d->segs.size()));
                    ++d->streamed_count;
                }
                if (trigger_bail) {
                    // Slot 1 (bail mode only): non-pure registered setter on SpriteRenderer.
                    d->bindings.push_back(
                        {0, hash("m_DirtyBailProbe"), int(ClassID::SpriteRenderer), 0, false, false, 1, d->streamed_count});
                    d->segs.push_back({0.f, 0.f, 0.f, 10.f, 0.f});
                    d->seg_begin.push_back(uint32_t(d->segs.size()));
                    ++d->streamed_count;
                } else {
                    // Slot 1 (steady mode): m_IsActive on ChildToggle stays 1.0 until t>=0.45, then flips to 0.0,
                    // exercising BOTH steady dirty_slots skipping AND mid-loop Active-change bail_dirty_to_linear!
                    d->bindings.push_back(
                        {hash("ChildToggle"), hash("m_IsActive"), int(ClassID::GameObject), 0, false, false, 1, d->streamed_count});
                    d->segs.push_back({0.f, 0.f, 0.f, 0.f, 1.f});
                    d->segs.push_back({0.45f, 0.f, 0.f, 0.f, 0.f});
                    d->seg_begin.push_back(uint32_t(d->segs.size()));
                    ++d->streamed_count;
                }
                // Slot 2: constant position on BoneLate (unchanged, comes AFTER slot 1).
                d->bindings.push_back({hash("BoneLate"), anim::kTransformPosition, 4, 0, false, false, 3, d->streamed_count});
                for (int k = 0; k < 3; ++k) {
                    d->segs.push_back({0.f, 0.f, 0.f, 0.f, 5.0f + k});
                    d->seg_begin.push_back(uint32_t(d->segs.size()));
                    ++d->streamed_count;
                }
                // Slot 3: moving position on BoneMove.
                d->bindings.push_back({hash("BoneMove"), anim::kTransformPosition, 4, 0, false, false, 3, d->streamed_count});
                for (int k = 0; k < 3; ++k) {
                    d->segs.push_back({0.f, 0.f, 0.f, 2.0f + k, 0.5f});
                    d->seg_begin.push_back(uint32_t(d->segs.size()));
                    ++d->streamed_count;
                }
                d->continuous_streamed_count = d->streamed_count;
                clip->data = d;
                clip->length = 1.f;
                clip->loop_time = true;
            }
            RuntimeAnimatorController ctrl(ClassID::AnimatorController);
            ctrl.clips = {clip.get()};
            {
                auto cd = std::make_shared<anim::ControllerData>();
                cd->needs_hold_tracking = !wd_on;
                cd->layers.emplace_back().state_machine = 0;
                auto& st = cd->state_machines.emplace_back().states.emplace_back();
                st.name_hash = hash("Run");
                st.full_path_hash = hash("Base.Run");
                st.write_defaults = wd_on;
                st.blend_tree_index = {0};
                st.blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                ctrl.data = cd;
            }

            std::vector<GameObject*> roots;
            std::vector<Transform*> b_const, b_late, b_move;
            for (int i = 0; i < 6; ++i) {
                auto* go = object("DirtyActor_" + std::to_string(i));
                roots.push_back(go);
                go->add_component(new render::SpriteRenderer());
                object("ChildToggle", go->transform());
                b_const.push_back(object("BoneConst", go->transform())->transform());
                b_late.push_back(object("BoneLate", go->transform())->transform());
                b_move.push_back(object("BoneMove", go->transform())->transform());
                auto* a = new Animator();
                a->controller = &ctrl;
                a->culling_mode = 0;
                go->add_component(a);
            }

            // Frame 0: bind + initial write (sets wrote_valid = true).
            s_bail_arm = false;
            s_bail_target = nullptr;
            anim::update(0.f, 0.f, 1.f);
            // Frame 1: warm up dirty_slots + FrameArena capacities.
            anim::update(dt, dt, 1.f);

            const uint64_t dirty_before = anim::parallel_anim_dirty_slot_commits_for_test();
            const uint64_t reallocs_before = anim::parallel_anim_arena_reallocs_for_test();

            std::vector<uint64_t> prev_tv(roots.size() * 3, 0);
            for (size_t i = 0; i < roots.size(); ++i) {
                Transform* ts[3] = {b_const[i], b_late[i], b_move[i]};
                for (size_t k = 0; k < 3; ++k) {
                    prev_tv[i * 3 + k] = ts[k]->transform_version;
                    ts[k]->set_has_changed(false);
                }
            }
            std::vector<unsigned char> out;
            auto snap = [&]() {
                for (size_t i = 0; i < roots.size(); ++i) {
                    Transform* ts[3] = {b_const[i], b_late[i], b_move[i]};
                    for (size_t k = 0; k < 3; ++k) {
                        Transform* t = ts[k];
                        const auto* p = reinterpret_cast<const unsigned char*>(&t->local_position);
                        out.insert(out.end(), p, p + sizeof(t->local_position));
                        out.push_back(t->transform_version != prev_tv[i * 3 + k] ? 1 : 0);
                        prev_tv[i * 3 + k] = t->transform_version;
                        out.push_back(t->has_changed() ? 1 : 0);
                        t->set_has_changed(false);
                    }
                }
            };

            // 10 steady frames: verify dirty_slots engages (when !trigger_bail && wd_on)
            // and tracked FrameArena/FrameJob buffers do 0 capacity reallocations.
            for (int f = 0; f < 10; ++f) {
                anim::update(dt, dt, 1.f);
                snap();
            }
            if (parallel) {
                check(anim::parallel_anim_arena_reallocs_for_test() == reallocs_before,
                      "tracked FrameArena/FrameJob buffers perform 0 capacity reallocations across steady parallel frames");
                if (wd_on && !trigger_bail) {
                    check(anim::parallel_anim_dirty_slot_commits_for_test() > dirty_before,
                          "dirty_slots fast commit path engages on steady parallel frames");
                }
            }

            // External Transform mutation followed immediately by dt == 0 stationary frame:
            // slots_out_synced == false must NOT serve stale s.out_stamp / sb.out!
            b_const[0]->set_local_position({-42.0f, 0.0f, 0.0f});
            anim::update(0.f, 0.f, 1.f);
            snap();
            check(std::fabs(b_const[0]->local_position.x - 1.0f) < 1e-5f,
                  "stationary dt==0 after dirty_slots + external Transform edit restores exact clip pose");

            // Step past t=0.45 in steady mode to exercise Kind::Active flip bail_dirty_to_linear!
            // Assert actual dirty-list bailout count increments (proving dirty_slots entered and bailed mid-loop).
            if (!trigger_bail) {
                anim::update(dt, dt, 1.f);  // re-establish written_valid & dirty_slots after dt==0
                const uint64_t bails_before = anim::parallel_anim_dirty_slot_bails_for_test();
                for (int f = 0; f < 5; ++f) {
                    anim::update(dt, dt, 1.f);
                    snap();
                }
                if (parallel && wd_on) {
                    check(anim::parallel_anim_dirty_slot_bails_for_test() > bails_before,
                          "Kind::Active flip genuinely enters dirty_slots and bails mid-loop to linear scan");
                }
            }

            // Mid-pass non-pure Registered setter: mutates BoneLate (slot 2) to 99.0;
            // linear scan restores BoneLate back to 5.0 on the exact same frame.
            if (trigger_bail) {
                anim::update(dt, dt, 1.f);
                s_bail_target = b_late[0];
                s_bail_arm = true;
                anim::update(dt, dt, 1.f);
                s_bail_arm = false;
                s_bail_target = nullptr;
                snap();
                check(std::fabs(b_late[0]->local_position.x - 5.0f) < 1e-5f,
                      "mid-pass script write restores later skipped slot identically to serial");
            }

            for (GameObject* go : roots) player::destroy_immediate(go);
            flush_graveyard();
            anim::set_skip_unchanged_for_test(-1);
            anim::set_write_eps_for_test(-1.f);
            return out;
        };

        for (bool wd : {true, false}) {
            for (bool bail : {false, true}) {
                const auto ser = run_dirty_suite(false, wd, bail);
                const auto par = run_dirty_suite(true, wd, bail);
                check(ser == par, "dirty_slots suite matches serial bit-for-bit (wd on/off, script bail, dt==0)");
            }
        }
    }

    // Regression test 3: MaterialRef mid-loop invalidation under dirty_slots.
    // Slot 0 swaps sharedMaterial[0] matA -> matB at t>=0.45 while Slot 1 is a constant Kind::Material
    // (_Fade=0.35 matching matA, differing from matB's 0.95). dirty_slots must enter, skip Slot 1 on
    // steady frames, then bail mid-loop on the swap frame and write _Fade=0.35 onto matB immediately.
    {
        auto run_matref_bail = [](bool parallel) -> std::vector<unsigned char> {
            anim::set_parallel_anim_for_test(parallel);
            anim::set_skip_unchanged_for_test(1);
            anim::set_write_eps_for_test(0.0f);

            const int32_t fade_id = render::property_id("_Fade");
            auto* mat_a = new render::Material();
            mat_a->props.set_float(fade_id, 0.35f);
            auto* mat_b = new render::Material();
            mat_b->props.set_float(fade_id, 0.95f);

            auto clip = std::make_unique<AnimationClip>();
            {
                auto d = std::make_shared<anim::ClipData>();
                d->loop_time = false;
                d->stop = 1.f;
                d->seg_begin.push_back(0);
                // Curves 0..2 (streamed continuous): moving BoneMove position so clip is not stationary.
                for (int k = 0; k < 3; ++k) {
                    d->segs.push_back({0.f, 0.f, 0.f, 1.5f + k, 0.1f});
                    d->seg_begin.push_back(uint32_t(d->segs.size()));
                    ++d->streamed_count;
                }
                d->continuous_streamed_count = d->streamed_count;
                // Curve 3 (streamed discrete PPtr): mat_a for t<0.45, mat_b for t>=0.45.
                d->segs.push_back({0.f, 0.f, 0.f, 0.f, 0.f});
                d->segs.push_back({0.45f, 0.f, 0.f, 0.f, 1.f});
                d->seg_begin.push_back(uint32_t(d->segs.size()));
                ++d->streamed_count;
                // Curve 4 (constant): _Fade = 0.35.
                d->constants = {0.35f};
                d->pptrs.resize(2);
                d->pptr_ids = {mat_a->instance_id, mat_b->instance_id};
                d->pptr_resolved = {1, 1};

                anim::Binding b_ref;
                b_ref.path = hash("fx");
                b_ref.type_id = int32_t(ClassID::SpriteRenderer);
                b_ref.custom_type = anim::kCustomRenderer;
                b_ref.attribute = 0;
                b_ref.first_curve = 3;
                b_ref.curves = 1;
                b_ref.is_pptr = true;

                anim::Binding b_mat;
                b_mat.path = hash("fx");
                b_mat.type_id = int32_t(ClassID::SpriteRenderer);
                b_mat.custom_type = anim::kCustomRendererMaterial;
                b_mat.attribute = (8u << 28) | (hash("_Fade") & 0x0fffffffu);
                b_mat.first_curve = d->streamed_count;  // constant 0
                b_mat.curves = 1;

                anim::Binding b_move{hash("BoneMove"), anim::kTransformPosition, 4, 0, false, false, 3, 0};
                d->bindings = {b_ref, b_mat, b_move};
                clip->data = d;
                clip->length = 1.f;
                clip->loop_time = false;
            }
            RuntimeAnimatorController ctrl(ClassID::AnimatorController);
            ctrl.clips = {clip.get()};
            {
                auto cd = std::make_shared<anim::ControllerData>();
                cd->needs_hold_tracking = false;
                cd->layers.emplace_back().state_machine = 0;
                auto& st = cd->state_machines.emplace_back().states.emplace_back();
                st.name_hash = hash("Swap");
                st.full_path_hash = hash("Base.Swap");
                st.write_defaults = true;
                st.blend_tree_index = {0};
                st.blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                ctrl.data = cd;
            }

            std::vector<GameObject*> roots;
            std::vector<render::SpriteRenderer*> srs;
            std::vector<Transform*> moves;
            for (int i = 0; i < 4; ++i) {
                auto* root = object("MatBail_" + std::to_string(i));
                roots.push_back(root);
                auto* fx = object("fx", root->transform());
                auto* sr = new render::SpriteRenderer();
                sr->push_shared_material(mat_a);
                fx->add_component(sr);
                srs.push_back(sr);
                moves.push_back(object("BoneMove", root->transform())->transform());
                auto* a = new Animator();
                a->controller = &ctrl;
                a->culling_mode = 0;
                root->add_component(a);
            }

            auto read_fade = [&](render::SpriteRenderer* sr) -> float {
                if (const auto* pb = sr->property_block_if_any())
                    if (const auto* pv = pb->find(fade_id)) return pv->as_float();
                if (auto* m = sr->active_material(0))
                    if (const auto* pv = m->props.find(fade_id)) return pv->as_float();
                return -1.0f;
            };

            std::vector<uint64_t> prev_tv(moves.size(), 0);
            for (size_t i = 0; i < moves.size(); ++i) {
                prev_tv[i] = moves[i]->transform_version;
                moves[i]->set_has_changed(false);
            }
            std::vector<unsigned char> out;
            auto snap = [&]() {
                for (size_t i = 0; i < roots.size(); ++i) {
                    const float fv = read_fade(srs[i]);
                    const int32_t mid = srs[i]->active_material(0) == mat_b ? 2 : 1;
                    const auto* fp = reinterpret_cast<const unsigned char*>(&fv);
                    const auto* mp = reinterpret_cast<const unsigned char*>(&mid);
                    out.insert(out.end(), fp, fp + sizeof(fv));
                    out.insert(out.end(), mp, mp + sizeof(mid));
                    const auto* p = reinterpret_cast<const unsigned char*>(&moves[i]->local_position);
                    out.insert(out.end(), p, p + sizeof(moves[i]->local_position));
                    out.push_back(moves[i]->transform_version != prev_tv[i] ? 1 : 0);
                    prev_tv[i] = moves[i]->transform_version;
                    out.push_back(moves[i]->has_changed() ? 1 : 0);
                    moves[i]->set_has_changed(false);
                }
            };

            anim::update(0.f, 0.f, 1.f);
            snap();
            const uint64_t dirty_before = anim::parallel_anim_dirty_slot_commits_for_test();
            const uint64_t bails_before = anim::parallel_anim_dirty_slot_bails_for_test();
            for (int f = 0; f < 10; ++f) {
                anim::update(dt, dt, 1.f);  // t = 0.033 .. 0.333 (< 0.45): steady dirty_slots
                snap();
            }
            if (parallel) {
                check(anim::parallel_anim_dirty_slot_commits_for_test() > dirty_before,
                      "MaterialRef test engages dirty_slots on steady frames before swap");
                check(anim::parallel_anim_dirty_slot_bails_for_test() == bails_before,
                      "MaterialRef test does not bail before material swap");
            }
            // Step across t = 0.45 -> MaterialRef swaps mat_a -> mat_b mid-loop.
            for (int f = 0; f < 6; ++f) {
                anim::update(dt, dt, 1.f);
                snap();
            }
            if (parallel) {
                check(anim::parallel_anim_dirty_slot_bails_for_test() > bails_before,
                      "MaterialRef mid-loop swap genuinely bails dirty_slots to linear scan");
            }
            for (size_t i = 0; i < srs.size(); ++i) {
                check(srs[i]->active_material(0) == mat_b && std::fabs(read_fade(srs[i]) - 0.35f) < 1e-5f,
                      "MaterialRef mid-loop bail writes _Fade=0.35 onto swapped mat_b (not 0.95)");
            }

            for (GameObject* go : roots) player::destroy_immediate(go);
            player::destroy_immediate(mat_a);
            player::destroy_immediate(mat_b);
            flush_graveyard();
            anim::set_skip_unchanged_for_test(-1);
            anim::set_write_eps_for_test(-1.f);
            return out;
        };

        check(run_matref_bail(false) == run_matref_bail(true),
              "MaterialRef mid-loop invalidation under dirty_slots matches serial bit-for-bit");
    }

    // Regression test 4: Mixed humanoid + generic-transform moving-to-stationary (dt == 0).
    // Kind::Human slots MUST stay in dirty_slots so out_stamp/sb.out are synced on moving frames
    // and dt==0 stationary frames never replay default muscles.
    {
        auto run_mixed_human_stationary = [](bool parallel, bool include_const_generic) -> std::vector<unsigned char> {
            anim::set_parallel_anim_for_test(parallel);
            anim::set_skip_unchanged_for_test(1);
            anim::set_write_eps_for_test(0.0f);

            Avatar av;
            auto& d = av.data;
            d.scale = 1.0f;
            d.human_pose.resize(bones);
            auto& axes = d.human.axes.emplace_back();
            axes.min = {-.7f, -.6f, -.5f};
            axes.max = {.8f, .9f, 1.0f};
            for (int j = 0; j < bones; ++j) {
                (j < 25 ? d.body : j < 40 ? d.left : d.right).push_back(j);
                d.to_avatar.push_back(j);
                d.skeleton.nodes.push_back({j ? 0 : -1, -1});
                d.skeleton.ids.push_back(hash(j == 0 ? bone(0) : (bone(0) + "/" + bone(j))));
                d.names.push_back(hash(bone(j)));
                d.human.nodes.push_back({j ? 0 : -1, 0});
                d.human_pose[j].t = {0.03f * (j % 4), 0.1f + 0.02f * j, 0.f};
            }
            d.mass.assign(25, 1.0f / 25.0f);

            auto clip = std::make_unique<AnimationClip>();
            {
                auto cd = std::make_shared<anim::ClipData>();
                cd->loop_time = true;
                cd->stop = 1.f;
                cd->seg_begin.push_back(0);
                // Humanoid body + muscles (clearly non-default values).
                for (uint32_t attr = 7; attr < 65; ++attr) {
                    anim::Binding b{0, attr, int(ClassID::Animator), anim::kCustomAnimatorMuscle};
                    b.first_curve = cd->streamed_count;
                    cd->bindings.push_back(b);
                    cd->segs.push_back({0.f, 0.f, 0.f, 0.4f, anim::human_default(attr) + 0.35f});
                    cd->seg_begin.push_back(uint32_t(cd->segs.size()));
                    ++cd->streamed_count;
                }
                // Moving generic Transform slot (so worker_skipped_slots == 0 when !include_const_generic).
                cd->bindings.push_back({hash("GenMove"), anim::kTransformPosition, 4, 0, false, false, 3, cd->streamed_count});
                for (int k = 0; k < 3; ++k) {
                    cd->segs.push_back({0.f, 0.f, 0.f, 2.0f + k, 0.25f});
                    cd->seg_begin.push_back(uint32_t(cd->segs.size()));
                    ++cd->streamed_count;
                }
                if (include_const_generic) {
                    cd->bindings.push_back(
                        {hash("GenConst"), anim::kTransformPosition, 4, 0, false, false, 3, cd->streamed_count});
                    for (int k = 0; k < 3; ++k) {
                        cd->segs.push_back({0.f, 0.f, 0.f, 0.f, 3.0f + k});
                        cd->seg_begin.push_back(uint32_t(cd->segs.size()));
                        ++cd->streamed_count;
                    }
                }
                cd->continuous_streamed_count = cd->streamed_count;
                clip->data = cd;
                clip->length = 1.f;
                clip->loop_time = true;
            }
            RuntimeAnimatorController ctrl(ClassID::AnimatorController);
            ctrl.clips = {clip.get()};
            {
                auto cd = std::make_shared<anim::ControllerData>();
                cd->needs_hold_tracking = false;
                cd->layers.emplace_back().state_machine = 0;
                auto& st = cd->state_machines.emplace_back().states.emplace_back();
                st.name_hash = hash("Walk");
                st.full_path_hash = hash("Base.Walk");
                st.write_defaults = true;
                st.blend_tree_index = {0};
                st.blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                ctrl.data = cd;
            }

            std::vector<GameObject*> roots;
            std::vector<Transform*> hips_list, arm_list, gen_move_list, gen_const_list;
            for (int k = 0; k < 4; ++k) {
                auto* go = object("MixHuman_" + std::to_string(k));
                roots.push_back(go);
                auto* hips = object(bone(0), go->transform());
                hips_list.push_back(hips->transform());
                Transform* arm = nullptr;
                for (int j = 1; j < bones; ++j) {
                    auto* bgo = object(bone(j), hips->transform());
                    bgo->transform()->set_local_position({0.1f * ((j % 3) - 1), 0.12f, 0.03f});
                    if (j == 13) arm = bgo->transform();
                }
                arm_list.push_back(arm);
                gen_move_list.push_back(object("GenMove", go->transform())->transform());
                gen_const_list.push_back(object("GenConst", go->transform())->transform());
                auto* a = new Animator();
                a->controller = &ctrl;
                a->set_avatar(&av);
                a->culling_mode = 0;
                go->add_component(a);
            }

            std::vector<uint64_t> prev_tv(roots.size() * 4, 0);
            for (size_t i = 0; i < roots.size(); ++i) {
                Transform* ts[4] = {hips_list[i], arm_list[i], gen_move_list[i], gen_const_list[i]};
                for (size_t k = 0; k < 4; ++k) {
                    prev_tv[i * 4 + k] = ts[k]->transform_version;
                    ts[k]->set_has_changed(false);
                }
            }
            std::vector<unsigned char> out;
            auto snap = [&]() {
                for (size_t i = 0; i < roots.size(); ++i) {
                    Transform* ts[4] = {hips_list[i], arm_list[i], gen_move_list[i], gen_const_list[i]};
                    for (size_t k = 0; k < 4; ++k) {
                        Transform* t = ts[k];
                        const auto* p = reinterpret_cast<const unsigned char*>(&t->local_position);
                        out.insert(out.end(), p, p + sizeof(t->local_position));
                        const auto* r = reinterpret_cast<const unsigned char*>(&t->local_rotation);
                        out.insert(out.end(), r, r + sizeof(t->local_rotation));
                        out.push_back(t->transform_version != prev_tv[i * 4 + k] ? 1 : 0);
                        prev_tv[i * 4 + k] = t->transform_version;
                        out.push_back(t->has_changed() ? 1 : 0);
                        t->set_has_changed(false);
                    }
                }
            };

            anim::update(0.f, 0.f, 1.f);
            const uint64_t dirty_before = anim::parallel_anim_dirty_slot_commits_for_test();
            anim::update(dt, dt, 1.f);
            anim::update(dt, dt, 1.f);
            snap();
            const Quaternion arm_rot_moving = arm_list[0]->local_rotation;
            if (parallel) {
                check(anim::parallel_anim_dirty_slot_commits_for_test() > dirty_before,
                      "mixed humanoid + generic clip engages dirty_slots on moving frames");
            }
            // Stationary dt == 0 immediately after moving dirty_slots frame (both clean and after external edit).
            anim::update(0.f, 0.f, 1.f);
            snap();
            check(std::fabs(arm_list[0]->local_rotation.x - arm_rot_moving.x) < 1e-5f &&
                      std::fabs(arm_list[0]->local_rotation.y - arm_rot_moving.y) < 1e-5f &&
                      std::fabs(arm_list[0]->local_rotation.z - arm_rot_moving.z) < 1e-5f &&
                      std::fabs(arm_list[0]->local_rotation.w - arm_rot_moving.w) < 1e-5f,
                  "mixed humanoid dt==0 keeps sampled muscles (does not replay default muscles)");

            // Mutate generic transform externally, then run dt == 0 stationary frame:
            // forces linear commit with sampled_writes==nullptr on slots_out_synced==true!
            gen_move_list[0]->set_local_position({-99.0f, 0.0f, 0.0f});
            anim::update(0.f, 0.f, 1.f);
            snap();
            check(std::fabs(arm_list[0]->local_rotation.x - arm_rot_moving.x) < 1e-5f &&
                      std::fabs(arm_list[0]->local_rotation.y - arm_rot_moving.y) < 1e-5f &&
                      std::fabs(arm_list[0]->local_rotation.z - arm_rot_moving.z) < 1e-5f &&
                      std::fabs(arm_list[0]->local_rotation.w - arm_rot_moving.w) < 1e-5f,
                  "mixed humanoid dt==0 after external Transform edit keeps exact sampled muscles");

            for (GameObject* go : roots) player::destroy_immediate(go);
            flush_graveyard();
            anim::set_skip_unchanged_for_test(-1);
            anim::set_write_eps_for_test(-1.f);
            return out;
        };

        for (bool inc_const : {false, true}) {
            check(run_mixed_human_stationary(false, inc_const) == run_mixed_human_stationary(true, inc_const),
                  "mixed humanoid + generic moving-to-stationary (dt==0) matches serial bit-for-bit");
        }
    }

    // Regression test 5: Earlier Animator callback modifying a later stationary Animator's bone
    // AFTER gather_frame() cached its stationary job (slots_out_synced == false).
    // valid_job() MUST reject the cached job via !can_reuse_cached_slots(*rt, false) before commit_job(),
    // both for non-pure callbacks and pure setters (where any_callback_ran stays false).
    {
        static Transform* s_cross_target = nullptr;
        static bool s_cross_arm = false;
        static int s_cross_mutated = 0;
        auto cross_cb = [](Component*, float) {
            if (s_cross_arm && s_cross_target) {
                s_cross_target->set_local_position({-77.0f, 0.0f, 0.0f});
                ++s_cross_mutated;
            }
        };
        anim::register_float_property(
            int(ClassID::SpriteRenderer), "m_CrossAnimMutProbe",
            [](Component*) -> float { return 0.0f; }, cross_cb, /*pure=*/false);
        anim::register_float_property(
            int(ClassID::SpriteRenderer), "m_CrossAnimPureProbe",
            [](Component*) -> float { return 0.0f; }, cross_cb, /*pure=*/true);

        auto run_cross_stationary = [](bool parallel, bool pure_mutator) -> std::vector<unsigned char> {
            anim::set_parallel_anim_for_test(parallel);
            anim::set_skip_unchanged_for_test(1);
            anim::set_write_eps_for_test(0.0f);

            auto earlier_clip = std::make_unique<AnimationClip>();
            {
                auto d = std::make_shared<anim::ClipData>();
                d->loop_time = true;
                d->stop = 1.f;
                d->seg_begin.push_back(0);
                // Non-zero constant value (1.0f != getter's 0.0f) so setter always executes even at t == 0.
                const char* prop_name = pure_mutator ? "m_CrossAnimPureProbe" : "m_CrossAnimMutProbe";
                d->bindings.push_back(
                    {0, hash(prop_name), int(ClassID::SpriteRenderer), 0, false, false, 1, 0});
                d->segs.push_back({0.f, 0.f, 0.f, 1.f, 1.f});
                d->seg_begin.push_back(uint32_t(d->segs.size()));
                d->streamed_count = 1;
                d->continuous_streamed_count = 1;
                earlier_clip->data = d;
                earlier_clip->length = 1.f;
                earlier_clip->loop_time = true;
            }
            RuntimeAnimatorController earlier_ctrl(ClassID::AnimatorController);
            earlier_ctrl.clips = {earlier_clip.get()};
            {
                auto cd = std::make_shared<anim::ControllerData>();
                cd->layers.emplace_back().state_machine = 0;
                auto& st = cd->state_machines.emplace_back().states.emplace_back();
                st.name_hash = hash("Cb");
                st.full_path_hash = hash("Base.Cb");
                st.write_defaults = true;
                st.blend_tree_index = {0};
                st.blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                earlier_ctrl.data = cd;
            }

            auto later_clip = std::make_unique<AnimationClip>();
            {
                auto d = std::make_shared<anim::ClipData>();
                d->loop_time = true;
                d->stop = 1.f;
                d->seg_begin.push_back(0);
                // Slot 0: constant BoneConst = {1, 2, 3} (skipped by dirty_slots on moving frame -> slots_out_synced=false).
                d->bindings.push_back({hash("BoneConst"), anim::kTransformPosition, 4, 0, false, false, 3, 0});
                for (int k = 0; k < 3; ++k) {
                    d->segs.push_back({0.f, 0.f, 0.f, 0.f, 1.0f + k});
                    d->seg_begin.push_back(uint32_t(d->segs.size()));
                    ++d->streamed_count;
                }
                // Slot 1: moving BoneMove.
                d->bindings.push_back({hash("BoneMove"), anim::kTransformPosition, 4, 0, false, false, 3, d->streamed_count});
                for (int k = 0; k < 3; ++k) {
                    d->segs.push_back({0.f, 0.f, 0.f, 2.0f + k, 0.5f});
                    d->seg_begin.push_back(uint32_t(d->segs.size()));
                    ++d->streamed_count;
                }
                d->continuous_streamed_count = d->streamed_count;
                later_clip->data = d;
                later_clip->length = 1.f;
                later_clip->loop_time = true;
            }
            RuntimeAnimatorController later_ctrl(ClassID::AnimatorController);
            later_ctrl.clips = {later_clip.get()};
            {
                auto cd = std::make_shared<anim::ControllerData>();
                cd->needs_hold_tracking = false;
                cd->layers.emplace_back().state_machine = 0;
                auto& st = cd->state_machines.emplace_back().states.emplace_back();
                st.name_hash = hash("Move");
                st.full_path_hash = hash("Base.Move");
                st.write_defaults = true;
                st.blend_tree_index = {0};
                st.blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                later_ctrl.data = cd;
            }

            std::vector<GameObject*> roots;
            GameObject* earlier_go = nullptr;
            {
                auto* go = object("EarlierCallbackActor");
                roots.push_back(go);
                earlier_go = go;
                go->add_component(new render::SpriteRenderer());
                auto* a = new Animator();
                a->controller = &earlier_ctrl;
                a->culling_mode = 0;
                a->keep_state_on_disable = true;
                go->add_component(a);
            }
            std::vector<Transform*> b_const, b_move;
            for (int i = 0; i < 4; ++i) {
                auto* go = object("LaterStationary_" + std::to_string(i));
                roots.push_back(go);
                b_const.push_back(object("BoneConst", go->transform())->transform());
                b_move.push_back(object("BoneMove", go->transform())->transform());
                auto* a = new Animator();
                a->controller = &later_ctrl;
                a->culling_mode = 0;
                go->add_component(a);
            }

            s_cross_arm = false;
            s_cross_target = nullptr;
            s_cross_mutated = 0;
            anim::update(0.f, 0.f, 1.f);
            // Deactivate earlier actor via player::set_active() while the 4 later actors advance in
            // parallel so dirty_slots commits and skips BoneConst (establishing slots_out_synced == false).
            player::set_active(earlier_go, false);
            const uint64_t dirty_before = anim::parallel_anim_dirty_slot_commits_for_test();
            anim::update(dt, dt, 1.f);
            anim::update(dt, dt, 1.f);  // dirty_slots skips BoneConst -> slots_out_synced == false
            if (parallel) {
                check(anim::parallel_anim_dirty_slot_commits_for_test() > dirty_before,
                      "cross-Animator stationary test establishes slots_out_synced==false via dirty_slots");
            }
            // Reactivate via player::set_active() so ActiveAnimatorTable re-indexes earlier_a.
            player::set_active(earlier_go, true);

            std::vector<uint64_t> prev_tv(b_const.size() * 2, 0);
            for (size_t i = 0; i < b_const.size(); ++i) {
                prev_tv[i * 2] = b_const[i]->transform_version;
                prev_tv[i * 2 + 1] = b_move[i]->transform_version;
                b_const[i]->set_has_changed(false);
                b_move[i]->set_has_changed(false);
            }

            // Now run stationary dt == 0 while earlier Animator's setter mutates LaterStationary_0's BoneConst
            // AFTER gather_frame() has already gathered cached_stamp jobs for LaterStationary_0..3!
            s_cross_target = b_const[0];
            s_cross_arm = true;
            anim::update(0.f, 0.f, 1.f);
            s_cross_arm = false;
            s_cross_target = nullptr;

            check(s_cross_mutated == 1,
                  "earlier Animator setter genuinely executed and mutated LaterStationary_0 BoneConst");
            check(std::fabs(b_const[0]->local_position.x - 1.0f) < 1e-5f &&
                      std::fabs(b_const[0]->local_position.y - 2.0f) < 1e-5f &&
                      std::fabs(b_const[0]->local_position.z - 3.0f) < 1e-5f,
                  "valid_job rejects cached stationary job when earlier setter mutates Transform after gather");

            std::vector<unsigned char> out;
            for (size_t i = 0; i < b_const.size(); ++i) {
                Transform* ts[2] = {b_const[i], b_move[i]};
                for (size_t k = 0; k < 2; ++k) {
                    Transform* t = ts[k];
                    const auto* p = reinterpret_cast<const unsigned char*>(&t->local_position);
                    out.insert(out.end(), p, p + sizeof(t->local_position));
                    out.push_back(t->transform_version != prev_tv[i * 2 + k] ? 1 : 0);
                    out.push_back(t->has_changed() ? 1 : 0);
                }
            }

            for (GameObject* go : roots) player::destroy_immediate(go);
            flush_graveyard();
            anim::set_skip_unchanged_for_test(-1);
            anim::set_write_eps_for_test(-1.f);
            return out;
        };

        for (bool pure_mut : {false, true}) {
            check(run_cross_stationary(false, pure_mut) == run_cross_stationary(true, pure_mut),
                  "earlier Animator mutating later stationary Animator matches serial bit-for-bit");
        }
    }

    // Regression test 6: Earlier slot setter replacing ClipData (freeing the original ClipData*)
    // and flushing the graveyard before a later PPtr slot commits in commit_pose().
    // Pre-resolving PPtr targets in commit_job() avoids use-after-free on ClipData* and preserves
    // serial graveyard-epoch semantics.
    {
        static AnimationClip* s_pptr_clip = nullptr;
        static std::shared_ptr<anim::ClipData> s_pptr_replacement;
        static std::weak_ptr<const anim::ClipData> s_pptr_old_weak;
        static bool s_pptr_arm = false;
        static int s_pptr_cb_ran = 0;
        static bool s_pptr_old_freed_in_cb = false;
        anim::register_float_property(
            int(ClassID::SpriteRenderer), "m_ReplaceClipDataProbe",
            [](Component*) -> float { return 0.0f; },
            [](Component*, float) {
                if (!s_pptr_arm || !s_pptr_clip) return;
                s_pptr_arm = false;
                ++s_pptr_cb_ran;
                // Replace ClipData shared_ptr so the old ClipData is freed immediately!
                s_pptr_clip->data = std::move(s_pptr_replacement);
                ++s_pptr_clip->data_version;
                s_pptr_old_freed_in_cb = s_pptr_old_weak.expired();
                // Also destroy a dummy object and flush the graveyard to advance graveyard_flush_epoch().
                auto* tmp = object("PptrFlushDummy");
                player::destroy_immediate(tmp);
                flush_graveyard();
            },
            /*pure=*/false);

        auto run_pptr_lifetime = [](bool parallel) -> std::vector<unsigned char> {
            anim::set_parallel_anim_for_test(parallel);
            anim::set_skip_unchanged_for_test(1);
            anim::set_write_eps_for_test(0.0f);

            auto* sprite_a = new render::Sprite();
            auto* sprite_b = new render::Sprite();

            auto make_clip_data = [&]() {
                auto d = std::make_shared<anim::ClipData>();
                d->loop_time = true;
                d->stop = 1.f;
                d->seg_begin.push_back(0);
                // Curve 0 (continuous): m_ReplaceClipDataProbe = 1 + t (never 0, triggers setter).
                d->segs.push_back({0.f, 0.f, 0.f, 1.f, 1.f});
                d->seg_begin.push_back(uint32_t(d->segs.size()));
                ++d->streamed_count;
                // Curves 1..3 (continuous): moving BoneMove position.
                for (int k = 0; k < 3; ++k) {
                    d->segs.push_back({0.f, 0.f, 0.f, 2.f + k, 0.25f});
                    d->seg_begin.push_back(uint32_t(d->segs.size()));
                    ++d->streamed_count;
                }
                d->continuous_streamed_count = d->streamed_count;
                // Curve 4 (discrete PPtr): sprite_a at t=0, sprite_b for t>=0.02.
                d->segs.push_back({0.f, 0.f, 0.f, 0.f, 0.f});
                d->segs.push_back({0.02f, 0.f, 0.f, 0.f, 1.f});
                d->seg_begin.push_back(uint32_t(d->segs.size()));
                ++d->streamed_count;
                d->pptrs.resize(2);
                d->pptr_ids = {sprite_a->instance_id, sprite_b->instance_id};
                d->pptr_resolved = {1, 1};
                d->pptr_count = 1;

                anim::Binding b_cb{0, hash("m_ReplaceClipDataProbe"), int(ClassID::SpriteRenderer), 0, false, false, 1, 0};
                anim::Binding b_sp{0, 0, int(ClassID::SpriteRenderer), anim::kCustomSpriteRenderer, true, false, 1, 4};
                anim::Binding b_mv{hash("BoneMove"), anim::kTransformPosition, 4, 0, false, false, 3, 1};
                d->bindings = {b_cb, b_sp, b_mv};
                return d;
            };

            auto clip = std::make_unique<AnimationClip>();
            clip->data = make_clip_data();
            clip->length = 1.f;
            clip->loop_time = true;
            RuntimeAnimatorController ctrl(ClassID::AnimatorController);
            ctrl.clips = {clip.get()};
            {
                auto cd = std::make_shared<anim::ControllerData>();
                cd->layers.emplace_back().state_machine = 0;
                auto& st = cd->state_machines.emplace_back().states.emplace_back();
                st.name_hash = hash("Swap");
                st.full_path_hash = hash("Base.Swap");
                st.write_defaults = true;
                st.blend_tree_index = {0};
                st.blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                ctrl.data = cd;
            }

            std::vector<GameObject*> roots;
            std::vector<render::SpriteRenderer*> srs;
            std::vector<Transform*> moves;
            for (int i = 0; i < 4; ++i) {
                auto* go = object("PptrLife_" + std::to_string(i));
                roots.push_back(go);
                auto* sr = new render::SpriteRenderer();
                sr->sprite = sprite_a;
                go->add_component(sr);
                srs.push_back(sr);
                moves.push_back(object("BoneMove", go->transform())->transform());
                auto* a = new Animator();
                a->controller = &ctrl;
                a->culling_mode = 0;
                go->add_component(a);
            }

            s_pptr_clip = clip.get();
            s_pptr_replacement = make_clip_data();
            s_pptr_old_weak = clip->data;
            s_pptr_arm = false;
            s_pptr_cb_ran = 0;
            s_pptr_old_freed_in_cb = false;
            anim::update(0.f, 0.f, 1.f);

            s_pptr_arm = true;
            anim::update(dt, dt, 1.f);
            s_pptr_arm = false;
            s_pptr_clip = nullptr;
            s_pptr_replacement.reset();
            s_pptr_old_weak.reset();

            check(s_pptr_cb_ran == 1, "ClipData replacement callback executed during commit_pose");
            check(s_pptr_old_freed_in_cb, "old ClipData was genuinely freed mid-commit_pose before PPtr slot");
            if (parallel) {
                check(anim::parallel_anim_jobs_for_test() == 4 &&
                          anim::parallel_anim_commits_for_test() >= 1,
                      "PPtr lifetime test dispatched 4 jobs and committed actor 0 via commit_job");
            }
            std::vector<unsigned char> out;
            for (size_t i = 0; i < srs.size(); ++i) {
                check(srs[i]->sprite == sprite_b, "PPtr sprite resolved cleanly after ClipData replacement");
                out.push_back(srs[i]->sprite == sprite_b ? 2 : (srs[i]->sprite == sprite_a ? 1 : 0));
                const auto* p = reinterpret_cast<const unsigned char*>(&moves[i]->local_position);
                out.insert(out.end(), p, p + sizeof(moves[i]->local_position));
            }

            for (GameObject* go : roots) player::destroy_immediate(go);
            player::destroy_immediate(sprite_a);
            player::destroy_immediate(sprite_b);
            flush_graveyard();
            anim::set_skip_unchanged_for_test(-1);
            anim::set_write_eps_for_test(-1.f);
            return out;
        };

        check(run_pptr_lifetime(false) == run_pptr_lifetime(true),
              "earlier setter replacing ClipData before later PPtr slot matches serial bit-for-bit");
    }

    // Regression test 7: Earlier slot callback (both non-pure Registered setter AND unaliased
    // skippable Kind::Active OnDisable hook) calling Animator.WriteDefaultValues() between earlier
    // and later Kind::Human slots must preserve exact serial slot-order HumanPose semantics.
    {
        static Animator* s_wd_anim = nullptr;
        static GameObject* s_wd_toggle_go = nullptr;
        static bool s_wd_arm = false;
        static int s_wd_cb_ran = 0;
        anim::register_float_property(
            int(ClassID::SpriteRenderer), "m_HumanWriteDefaultsProbe",
            [](Component*) -> float { return 0.0f; },
            [](Component* c, float) {
                if (!s_wd_arm || !s_wd_anim || !c || c->game_object != s_wd_anim->game_object) return;
                s_wd_arm = false;
                ++s_wd_cb_ran;
                anim::write_defaults(s_wd_anim);
            },
            /*pure=*/false);
        add_game_object_activity_hook([](GameObject* go) {
            if (!s_wd_arm || !s_wd_anim || !s_wd_toggle_go || go != s_wd_toggle_go || go->active_self()) return;
            s_wd_arm = false;
            ++s_wd_cb_ran;
            anim::write_defaults(s_wd_anim);
        });

        auto run_human_wd_order = [](bool parallel, bool use_active_slot) -> std::vector<unsigned char> {
            anim::set_parallel_anim_for_test(parallel);
            anim::set_skip_unchanged_for_test(1);
            anim::set_write_eps_for_test(0.0f);

            Avatar av;
            auto& d = av.data;
            d.scale = 1.0f;
            d.human_pose.resize(bones);
            auto& axes = d.human.axes.emplace_back();
            axes.min = {-.7f, -.6f, -.5f};
            axes.max = {.8f, .9f, 1.0f};
            for (int j = 0; j < bones; ++j) {
                (j < 25 ? d.body : j < 40 ? d.left : d.right).push_back(j);
                d.to_avatar.push_back(j);
                d.skeleton.nodes.push_back({j ? 0 : -1, -1});
                d.skeleton.ids.push_back(hash(j == 0 ? bone(0) : (bone(0) + "/" + bone(j))));
                d.names.push_back(hash(bone(j)));
                d.human.nodes.push_back({j ? 0 : -1, 0});
                d.human_pose[j].t = {0.03f * (j % 4), 0.12f + 0.02f * j, 0.f};
            }
            d.mass.assign(25, 1.0f / 25.0f);

            auto clip = std::make_unique<AnimationClip>();
            {
                auto cd = std::make_shared<anim::ClipData>();
                cd->loop_time = true;
                cd->stop = 1.f;
                cd->seg_begin.push_back(0);
                // Slot 0: earlier Human muscle (attr 42 = Spine flexion, joint 7) -- wiped by WriteDefaultValues().
                {
                    anim::Binding b{0, 42u, int(ClassID::Animator), anim::kCustomAnimatorMuscle};
                    b.first_curve = cd->streamed_count;
                    cd->bindings.push_back(b);
                    cd->segs.push_back({0.f, 0.f, 0.f, 0.5f, 0.8f});
                    cd->seg_begin.push_back(uint32_t(cd->segs.size()));
                    ++cd->streamed_count;
                }
                // Slot 1: either unaliased skippable Kind::Active (m_IsActive) or non-pure Registered setter
                // calling anim::write_defaults(a) mid-loop!
                if (use_active_slot) {
                    anim::Binding b{hash("ChildToggle"), hash("m_IsActive"), int(ClassID::GameObject), 0, false, false, 1,
                                    cd->streamed_count};
                    cd->bindings.push_back(b);
                    cd->segs.push_back({0.f, 0.f, 0.f, 0.f, 1.f});
                    cd->segs.push_back({0.02f, 0.f, 0.f, 0.f, 0.f});
                    cd->seg_begin.push_back(uint32_t(cd->segs.size()));
                    ++cd->streamed_count;
                } else {
                    anim::Binding b{0, hash("m_HumanWriteDefaultsProbe"), int(ClassID::SpriteRenderer), 0, false, false, 1,
                                    cd->streamed_count};
                    cd->bindings.push_back(b);
                    cd->segs.push_back({0.f, 0.f, 0.f, 1.f, 1.f});
                    cd->seg_begin.push_back(uint32_t(cd->segs.size()));
                    ++cd->streamed_count;
                }
                // Slot 2..: later Human body + LeftUpperArm muscles (attr 81..83, joint 13) -- MUST survive WriteDefaultValues()!
                for (uint32_t attr : {7u, 8u, 9u, 10u, 11u, 12u, 13u, 81u, 82u, 83u}) {
                    anim::Binding b{0, attr, int(ClassID::Animator), anim::kCustomAnimatorMuscle};
                    b.first_curve = cd->streamed_count;
                    cd->bindings.push_back(b);
                    cd->segs.push_back({0.f, 0.f, 0.f, 0.4f, anim::human_default(attr) + 0.65f});
                    cd->seg_begin.push_back(uint32_t(cd->segs.size()));
                    ++cd->streamed_count;
                }
                cd->continuous_streamed_count = cd->streamed_count;
                clip->data = cd;
                clip->length = 1.f;
                clip->loop_time = true;
            }
            RuntimeAnimatorController ctrl(ClassID::AnimatorController);
            ctrl.clips = {clip.get()};
            {
                auto cd = std::make_shared<anim::ControllerData>();
                cd->layers.emplace_back().state_machine = 0;
                auto& st = cd->state_machines.emplace_back().states.emplace_back();
                st.name_hash = hash("Pose");
                st.full_path_hash = hash("Base.Pose");
                st.write_defaults = true;
                st.blend_tree_index = {0};
                st.blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                ctrl.data = cd;
            }

            std::vector<GameObject*> roots;
            std::vector<Animator*> anims;
            std::vector<Transform*> tracked;
            GameObject* actor0_toggle = nullptr;
            for (int k = 0; k < 4; ++k) {
                auto* go = object("HumanWdOrder_" + std::to_string(k));
                roots.push_back(go);
                go->add_component(new render::SpriteRenderer());
                auto* toggle = object("ChildToggle", go->transform());
                toggle->mark_ui_observed();  // ensures activity hook fires on SetActive(false)
                if (k == 0) actor0_toggle = toggle;
                auto* hips = object(bone(0), go->transform());
                tracked.push_back(hips->transform());
                for (int j = 1; j < bones; ++j) {
                    auto* bgo = object(bone(j), hips->transform());
                    bgo->transform()->set_local_position({0.1f * ((j % 3) - 1), 0.12f, 0.03f});
                    tracked.push_back(bgo->transform());
                }
                auto* a = new Animator();
                a->controller = &ctrl;
                a->set_avatar(&av);
                a->culling_mode = 0;
                go->add_component(a);
                anims.push_back(a);
            }

            s_wd_anim = anims[0];
            s_wd_toggle_go = use_active_slot ? actor0_toggle : nullptr;
            s_wd_arm = false;
            s_wd_cb_ran = 0;
            anim::update(0.f, 0.f, 1.f);
            if (use_active_slot) {
                check(anims[0]->runtime && !anims[0]->runtime->has_script_non_skippable &&
                          anims[0]->runtime->has_callback_capable_slot,
                      "unaliased Kind::Active sets has_callback_capable_slot while leaving has_script_non_skippable false");
            }
            Transform* actor0_spine = anim::human_bone(anims[0], 7);
            Transform* actor0_larm = anim::human_bone(anims[0], 13);
            check(actor0_spine != nullptr && actor0_larm != nullptr, "humanoid bones 7 and 13 mapped");

            s_wd_arm = true;
            anim::update(dt, dt, 1.f);
            s_wd_arm = false;
            s_wd_anim = nullptr;
            s_wd_toggle_go = nullptr;

            check(s_wd_cb_ran == 1, "WriteDefaultValues callback ran mid-loop on actor 0");
            if (parallel) {
                check(anim::parallel_anim_jobs_for_test() == 4 &&
                          anim::parallel_anim_commits_for_test() >= 1,
                      "humanoid WriteDefaultValues ordering test ran through commit_job");
            }
            // Spine (slot 0, before callback) was reset to identity rest rotation; LeftUpperArm (after callback)
            // was written after WriteDefaultValues() and must remain non-identity!
            check(std::fabs(actor0_spine->local_rotation.x) < 1e-5f &&
                      std::fabs(actor0_spine->local_rotation.y) < 1e-5f &&
                      std::fabs(actor0_spine->local_rotation.z) < 1e-5f,
                  "Human slot before WriteDefaultValues callback stays reset to default");
            check(std::fabs(actor0_larm->local_rotation.x) + std::fabs(actor0_larm->local_rotation.y) +
                          std::fabs(actor0_larm->local_rotation.z) > 0.05f,
                  "Human slot after WriteDefaultValues callback retains animated pose");

            std::vector<unsigned char> out;
            for (Transform* t : tracked) {
                const auto* p = reinterpret_cast<const unsigned char*>(&t->local_position);
                out.insert(out.end(), p, p + sizeof(t->local_position));
                const auto* r = reinterpret_cast<const unsigned char*>(&t->local_rotation);
                out.insert(out.end(), r, r + sizeof(t->local_rotation));
            }

            for (GameObject* go : roots) player::destroy_immediate(go);
            flush_graveyard();
            anim::set_skip_unchanged_for_test(-1);
            anim::set_write_eps_for_test(-1.f);
            return out;
        };

        for (bool use_active : {false, true}) {
            check(run_human_wd_order(false, use_active) == run_human_wd_order(true, use_active),
                  "humanoid WriteDefaultValues callback ordering matches serial bit-for-bit");
        }
    }
    // Behaviour bindings without submachine entry still execute in parallel with bit-exact parity.
    {
        auto run_beh = [](bool parallel) {
            anim::set_parallel_anim_for_test(parallel);
            Scene scene(4, false);
            for (auto& actor : scene.group) {
                auto d = std::make_shared<anim::ControllerData>(*actor.a->controller->data);
                d->behaviour_bindings.push_back({uint32_t(hash("Sub.Entry")), 0, 12345});
                actor.a->controller->data = std::move(d);
            }
            anim::update(0, 0, 1);
            std::vector<unsigned char> snap;
            for (int i = 0; i < 4; ++i) {
                anim::update(dt, dt, 1);
                if (i == 0) {
                    check(anim::parallel_anim_jobs_for_test() == (parallel ? 4 : 0), "behaviour_bindings parallel jobs");
                    check(anim::parallel_anim_commits_for_test() == (parallel ? 4 : 0), "behaviour_bindings parallel commits");
                }
                scene.snapshot(snap);
            }
            return snap;
        };
        check(run_beh(false) == run_beh(true), "behaviour_bindings parallel bit parity");
    }
    // A non-invalidating callback on an earlier Animator commits later parallel jobs and keeps speculation active.
    {
        auto run_benign_cb = [](bool parallel) {
            anim::set_parallel_anim_for_test(parallel);
            Scene scene(4, true);
            anim::update(0, 0, 1);
            static int cb_hits = 0;
            cb_hits = 0;
            anim::set_event_observer_for_test([](GameObject*, const anim::Event&) { ++cb_hits; });
            std::vector<unsigned char> snap;
            for (int i = 0; i < 3; ++i) {
                anim::update(dt, dt, 1);
                if (i == 0) {
                    check(cb_hits > 0, "benign callback fired");
                    check(anim::parallel_anim_jobs_for_test() == (parallel ? 4 : 0), "benign cb frame 0 jobs");
                    check(anim::parallel_anim_commits_for_test() == (parallel ? 4 : 0), "benign cb frame 0 commits");
                } else if (i == 1) {
                    check(anim::parallel_anim_jobs_for_test() == (parallel ? 4 : 0), "benign cb keeps frame 1 parallel");
                    check(anim::parallel_anim_commits_for_test() == (parallel ? 4 : 0), "benign cb frame 1 commits");
                }
                scene.snapshot(snap);
            }
            anim::set_event_observer_for_test(nullptr);
            return snap;
        };
        check(run_benign_cb(false) == run_benign_cb(true), "benign callback parallel bit parity");
    }
    // Unrelated graveyard flushes leave HumanRig ready for parallel worker sampling.
    {
        anim::set_parallel_anim_for_test(true);
        Scene scene(4, false);
        anim::update(0, 0, 1);
        auto* tmp = new GameObject();
        retire_object(tmp);
        flush_graveyard();
        anim::update(dt, dt, 1);
        check(anim::parallel_anim_jobs_for_test() == 4, "unrelated flush keeps HumanRig parallel");
        check(anim::parallel_anim_commits_for_test() == 4, "unrelated flush commits HumanRig parallel");
    }
    // Unrelated graveyard flushes must not advance cull_retire_epoch(); retiring a cull_bound
    // object must advance it immediately, and fused parallel commits + LPT order stay bit-exact.
    {
        auto run_fused_parity = [](bool parallel) {
            anim::set_parallel_anim_for_test(parallel);
            Scene scene(6, false);
            anim::update(0, 0, 1);
            std::vector<unsigned char> snap;
            for (int step = 0; step < 4; ++step) {
                const uint64_t ce0 = cull_retire_epoch();
                auto* unrelated = new GameObject();
                retire_object(unrelated);
                flush_graveyard();
                check(cull_retire_epoch() == ce0, "unrelated flush keeps cull_retire_epoch stable");
                anim::update(dt, dt, 1);
                if (parallel) {
                    check(anim::parallel_anim_jobs_for_test() == 6, "LPT parallel job count");
                    check(anim::parallel_anim_commits_for_test() == 6, "fused parallel commit count");
                }
                scene.snapshot(snap);
            }
            auto* bound_obj = new GameObject();
            bound_obj->mark_cull_bound();
            const uint64_t ce_before = cull_retire_epoch();
            retire_object(bound_obj);
            check(cull_retire_epoch() != ce_before, "retiring cull_bound object bumps cull_retire_epoch");
            flush_graveyard();
            return snap;
        };
        check(run_fused_parity(false) == run_fused_parity(true), "fused parallel commit + LPT bit parity");
    }
    // Loop-delta FastClipMap (single-clip + multi-clip BlendTree + direct_out) and top-down
    // depth-ordered Transform slot grouping stay bit-exact between serial and parallel paths.
    {
        auto run_anim61_parity = [](bool parallel, bool check_depth_order) {
            anim::set_parallel_anim_for_test(parallel);
            std::vector<std::unique_ptr<AnimationClip>> clips;
            std::vector<std::unique_ptr<RuntimeAnimatorController>> ctrls;
            render::Sprite sp0, sp1;
            auto make_loop_clip = [&](int variant) {
                auto d = std::make_shared<anim::ClipData>();
                d->loop_time = true;
                d->loop_blend = true;
                d->stop = 1.f;
                d->seg_begin.push_back(0);
                auto curve = [&](float start, float slope) {
                    d->segs.push_back({0.f, .02f, -.01f, slope, start});
                    d->segs.push_back({.4f, -.01f, .02f, -slope, start + slope * .4f});
                    d->seg_begin.push_back(uint32_t(d->segs.size()));
                    ++d->streamed_count;
                };
                // Bind deep child bones FIRST (B4 -> B0) to exercise top-down depth sorting.
                const std::string paths[5] = {
                    "B0", "B0/B1", "B0/B1/B2", "B0/B1/B2/B3", "B0/B1/B2/B3/B4"
                };
                const float s = variant ? -1.f : 1.f;
                for (int bi = 4; bi >= 0; --bi) {
                    const uint32_t ph = hash(paths[bi]);
                    d->bindings.push_back({ph, anim::kTransformPosition, 4, 0, false, false, 3, d->streamed_count});
                    for (int k = 0; k < 3; ++k) curve(.1f * float(bi + 1), s * .25f * float(k + 1));
                    if (bi & 1) {
                        d->bindings.push_back({ph, anim::kTransformEuler, 4, uint8_t(bi % 6), false, false, 3, d->streamed_count});
                        for (int k = 0; k < 3; ++k) curve(10.f * float(bi + k), s * 30.f);
                    } else {
                        d->bindings.push_back({ph, anim::kTransformRotation, 4, 0, false, false, 4, d->streamed_count});
                        for (int k = 0; k < 4; ++k) curve(k == 3 ? 1.f : .1f * s, .2f);
                    }
                }
                d->bindings.push_back({0, hash("ParamOut"), int(ClassID::Animator), 0, false, false, 1, d->streamed_count});
                curve(.2f, s * .5f);
                d->continuous_streamed_count = d->streamed_count;
                d->bindings.push_back({0, 0, int(ClassID::SpriteRenderer), anim::kCustomSpriteRenderer, true, false, 1, d->streamed_count});
                curve(float(variant), 0.f);
                d->segs.back().d = float(1 - variant);
                d->pptrs.resize(2);
                d->pptr_ids = {sp0.instance_id, sp1.instance_id};
                d->pptr_resolved = {1, 1};
                // Constant scale bindings: one with zero loop_delta, one with non-zero loop_delta.
                const uint32_t cb = d->streamed_count;
                d->bindings.push_back({hash(paths[0]), anim::kTransformScale, 4, 0, false, false, 3, cb});
                d->bindings.push_back({hash(paths[4]), anim::kTransformScale, 4, 0, false, false, 3, cb + 3});
                d->constants = {1.1f, 1.2f, 1.3f, 0.9f, 0.95f, 1.05f};
                d->loop_deltas.resize(d->bindings.size(), {0, 0, 0, 1});
                // Non-zero loop_deltas on pos, rot(quat), rot(euler), float1, and 2nd constant scale:
                d->loop_deltas[0] = {-.15f, .05f, .02f, 1.f};
                d->loop_deltas[1] = {.03f, -.02f, .04f, .998f};
                d->loop_deltas[3] = {-.02f, .05f, -.01f, .998f};
                d->loop_deltas[10] = {.25f, 0.f, 0.f, 1.f};
                d->loop_deltas[d->bindings.size() - 1] = {.1f, -.05f, .02f, 1.f};
                auto& c = clips.emplace_back(std::make_unique<AnimationClip>());
                c->data = d;
                c->length = 1.f;
                c->loop_time = true;
                return c.get();
            };

            auto make_ctrl = [&](bool blend) {
                auto& ctrl = ctrls.emplace_back(std::make_unique<RuntimeAnimatorController>(ClassID::AnimatorController));
                ctrl->clips = {make_loop_clip(0), make_loop_clip(1)};
                auto cd = std::make_shared<anim::ControllerData>();
                cd->parameters = {{hash("Blend"), anim::kParamFloat, .37f}, {hash("ParamOut"), anim::kParamFloat, 0.f}};
                cd->needs_hold_tracking = false;
                auto& layer = cd->layers.emplace_back();
                layer.state_machine = 0;
                auto& sm = cd->state_machines.emplace_back();
                auto& st = sm.states.emplace_back();
                st.name_hash = hash("Loop");
                st.full_path_hash = hash("Base.Loop");
                st.blend_tree_index = {0};
                auto& nodes = st.blend_trees.emplace_back().nodes;
                if (blend) {
                    auto& root_n = nodes.emplace_back();
                    root_n.type = anim::kBlend1D;
                    root_n.param_x = hash("Blend");
                    root_n.children = {1, 2};
                    root_n.thresholds = {0.f, 1.f};
                    nodes.emplace_back().clip_index = 0;
                    nodes.emplace_back().clip_index = 1;
                } else {
                    nodes.emplace_back().clip_index = 0;
                }
                ctrl->data = cd;
                return ctrl.get();
            };

            auto* ctrl_single = make_ctrl(false);
            auto* ctrl_blend = make_ctrl(true);
            struct RigActor {
                Animator* a;
                std::vector<Transform*> chain;
                render::SpriteRenderer* sr;
            };
            std::vector<RigActor> rigs;
            for (int i = 0; i < 6; ++i) {
                auto* root = object("Anim61Rig_" + std::to_string(i));
                auto* sr = new render::SpriteRenderer();
                root->add_component(sr);
                auto* a = new Animator();
                a->controller = (i & 1) ? ctrl_blend : ctrl_single;
                a->culling_mode = 0;
                root->add_component(a);
                std::vector<Transform*> chain;
                Transform* p = root->transform();
                for (int bi = 0; bi < 5; ++bi) {
                    auto* bgo = object("B" + std::to_string(bi), p);
                    p = bgo->transform();
                    chain.push_back(p);
                }
                rigs.push_back({a, std::move(chain), sr});
            }

            anim::update(0.f, 0.f, 1.f);
            if (check_depth_order) {
                for (const auto& r : rigs) {
                    const auto* rt = r.a->runtime.get();
                    check(rt != nullptr && rt->bound, "anim61 rig bound");
                    uint16_t prev_depth = 0;
                    for (const anim::Slot& sl : rt->slots) {
                        if (sl.kind <= anim::Kind::Scale && sl.target_ptr &&
                            sl.target_ptr->class_id == ClassID::Transform) {
                            const uint16_t d = anim::transform_depth(static_cast<const Transform*>(sl.target_ptr));
                            check(d >= prev_depth, "group_transform_trs_slots top-down depth order");
                            prev_depth = d;
                        }
                    }
                }
            }
            std::vector<unsigned char> snap;
            auto append = [&](const auto& v) {
                const auto* bytes = reinterpret_cast<const unsigned char*>(&v);
                snap.insert(snap.end(), bytes, bytes + sizeof v);
            };
            for (int step = 0; step < 6; ++step) {
                // Warm world-pose cache on deepest bone before step so top-down dirty invalidation is exercised.
                for (const auto& r : rigs) (void)r.chain.back()->position();
                anim::update(dt, dt, 1.f);
                if (parallel) {
                    check(anim::parallel_anim_jobs_for_test() == 6, "anim61 parallel loop-delta job count");
                    check(anim::parallel_anim_commits_for_test() == 6, "anim61 parallel loop-delta commit count");
                }
                for (const auto& r : rigs) {
                    for (Transform* tr : r.chain) {
                        append(tr->local_position);
                        append(tr->local_rotation);
                        append(tr->local_scale);
                        append(tr->position());
                    }
                    const float pval = anim::get_float(r.a, hash("ParamOut"));
                    append(pval);
                    const int32_t sid = r.sr->sprite == &sp0 ? 1 : (r.sr->sprite == &sp1 ? 2 : 0);
                    append(sid);
                }
            }
            for (const auto& r : rigs) {
                for (Transform* tr : r.chain) retire_object(tr->game_object);
                retire_object(r.a->game_object);
            }
            flush_graveyard();
            return snap;
        };
        check(run_anim61_parity(false, true) == run_anim61_parity(true, false),
              "loop-delta FastClipMap + direct_out + top-down depth order bit parity");
    }
    // Multi-clip Direct BlendTree (4 simultaneous positive weights) with mixed constant
    // (quat/euler/pos/scale/float1) + dynamic curves: compare forced-unsplit reference against
    // const-split serial & parallel paths byte-for-byte, and verify has_changed, transform_version,
    // and skip_write_stats.
    {
        auto run_multiclip_const_split_parity = [](bool parallel, bool force_unsplit, bool check_stats) {
            anim::set_parallel_anim_for_test(parallel);
            anim::set_skip_unchanged_for_test(1);
            anim::set_write_eps_for_test(0.0f);
            std::vector<std::unique_ptr<AnimationClip>> clips;
            std::vector<std::unique_ptr<RuntimeAnimatorController>> ctrls;
            auto make_bt_clip = [&](int variant, bool heavy) {
                auto d = std::make_shared<anim::ClipData>();
                d->loop_time = true;
                d->stop = 1.f;
                d->seg_begin.push_back(0);
                auto curve = [&](float start, float slope) {
                    d->segs.push_back({0.f, .01f, -.005f, slope, start});
                    d->segs.push_back({.5f, -.01f, .005f, -slope, start + slope * .5f});
                    d->seg_begin.push_back(uint32_t(d->segs.size()));
                    ++d->streamed_count;
                };
                const float s = float(variant + 1);
                // Dynamic curves on B0 (pos + quat), B1 (euler):
                d->bindings.push_back({hash("B0"), anim::kTransformPosition, 4, 0, false, false, 3, d->streamed_count});
                for (int k = 0; k < 3; ++k) curve(.1f * s, .2f * float(k + 1) * (variant & 1 ? -1.f : 1.f));
                d->bindings.push_back({hash("B0"), anim::kTransformRotation, 4, 0, false, false, 4, d->streamed_count});
                for (int k = 0; k < 4; ++k) curve(k == 3 ? 1.f : .05f * s, .15f);
                if (heavy) {
                    d->bindings.push_back({hash("B0/B1"), anim::kTransformEuler, 4, 4, false, false, 3, d->streamed_count});
                    for (int k = 0; k < 3; ++k) curve(15.f * s, 25.f * (k == 1 ? -1.f : 1.f));
                }
                d->continuous_streamed_count = d->streamed_count;
                // Constant curves: unnormalized quat, euler, pos, scale, float1
                uint32_t cidx = d->streamed_count;
                auto add_const = [&](uint32_t path, uint32_t attr, int tid, uint8_t ct, std::initializer_list<float> vals) {
                    d->bindings.push_back({path, attr, tid, ct, false, false, uint8_t(vals.size()), cidx});
                    for (float v : vals) {
                        d->constants.push_back(v);
                        ++cidx;
                    }
                };
                // Constant curves on independent sibling bones B2/B3 (children of root, not under
                // moving B0/B1 so B0's move does not propagate has_changed down to B2/B3):
                const float qsign = (variant == 1) ? -1.f : 1.f;
                add_const(hash("B2"), anim::kTransformRotation, 4, 0,
                          {qsign * .2f, qsign * .4f, qsign * -.1f, qsign * 1.8f});
                add_const(hash("B2"), anim::kTransformPosition, 4, 0, {.5f * s, -.25f, .75f});
                add_const(hash("B2"), anim::kTransformScale, 4, 0, {1.f, 1.f + .1f * s, 1.f});
                add_const(hash("B3"), anim::kTransformEuler, 4, 4, {10.f * s, -20.f, 5.f});
                add_const(0, hash("ParamConst"), int(ClassID::Animator), 0, {.25f * s});
                if (force_unsplit) {
                    // Two bindings to an isolated dummy parameter force fcm->all_unique_slots == false
                    // (exercising the unsplit fcm->binds reference loop) without altering B0..B3/ParamConst.
                    add_const(0, hash("DummyDup"), int(ClassID::Animator), 0, {1.f});
                    add_const(0, hash("DummyDup"), int(ClassID::Animator), 0, {1.f});
                }
                auto& c = clips.emplace_back(std::make_unique<AnimationClip>());
                c->data = d;
                c->length = 1.f;
                c->loop_time = true;
                return c.get();
            };

            auto make_4clip_direct_bt = [&](bool heavy) {
                auto& ctrl = ctrls.emplace_back(std::make_unique<RuntimeAnimatorController>(ClassID::AnimatorController));
                ctrl->clips = {make_bt_clip(0, heavy), make_bt_clip(1, heavy), make_bt_clip(2, heavy), make_bt_clip(3, heavy)};
                auto cd = std::make_shared<anim::ControllerData>();
                cd->parameters = {
                    {hash("W0"), anim::kParamFloat, .40f},
                    {hash("W1"), anim::kParamFloat, .25f},
                    {hash("W2"), anim::kParamFloat, .20f},
                    {hash("W3"), anim::kParamFloat, .15f},
                    {hash("ParamConst"), anim::kParamFloat, 0.f},
                    {hash("DummyDup"), anim::kParamFloat, 0.f},
                };
                cd->needs_hold_tracking = false;
                auto& layer = cd->layers.emplace_back();
                layer.state_machine = 0;
                auto& sm = cd->state_machines.emplace_back();
                auto& st = sm.states.emplace_back();
                st.name_hash = hash("DirectBT");
                st.full_path_hash = hash("Base.DirectBT");
                st.blend_tree_index = {0};
                auto& nodes = st.blend_trees.emplace_back().nodes;
                auto& root_n = nodes.emplace_back();
                root_n.type = anim::kBlendDirect;
                root_n.children = {1, 2, 3, 4};
                root_n.direct_params = {hash("W0"), hash("W1"), hash("W2"), hash("W3")};
                for (int ci = 0; ci < 4; ++ci) nodes.emplace_back().clip_index = uint32_t(ci);
                ctrl->data = cd;
                return ctrl.get();
            };

            auto* ctrl_light = make_4clip_direct_bt(false);
            auto* ctrl_heavy = make_4clip_direct_bt(true);
            struct Actor {
                Animator* a;
                Transform* b0;
                Transform* b1;
                Transform* b2;
                Transform* b3;
            };
            std::vector<Actor> actors;
            for (int i = 0; i < 6; ++i) {
                auto* root = object("BTConstSplit_" + std::to_string(i));
                auto* a = new Animator();
                a->controller = (i >= 3) ? ctrl_heavy : ctrl_light;
                a->culling_mode = 0;
                root->add_component(a);
                auto* b0 = object("B0", root->transform())->transform();
                auto* b1 = object("B1", b0)->transform();
                auto* b2 = object("B2", root->transform())->transform();
                auto* b3 = object("B3", root->transform())->transform();
                actors.push_back({a, b0, b1, b2, b3});
            }
            anim::update(0.f, 0.f, 1.f);
            std::vector<unsigned char> snap;
            auto append = [&](const auto& v) {
                const auto* bytes = reinterpret_cast<const unsigned char*>(&v);
                snap.insert(snap.end(), bytes, bytes + sizeof v);
            };
            for (int step = 0; step < 8; ++step) {
                const float dstep = (step == 4) ? 0.f : dt;
                uint64_t b0_ver_before = actors[3].b0->transform_version;
                uint64_t b2_ver_before = actors[3].b2->transform_version;
                uint64_t b3_ver_before = actors[3].b3->transform_version;
                for (const auto& ac : actors) {
                    ac.b0->set_has_changed(false);
                    ac.b1->set_has_changed(false);
                    ac.b2->set_has_changed(false);
                    ac.b3->set_has_changed(false);
                }
                anim::reset_skip_write_stats();
                anim::update(dstep, dstep, 1.f);
                const auto stats = anim::skip_write_stats();
                if (parallel) {
                    const size_t expected = (dstep == 0.f) ? 0u : 6u;
                    check(anim::parallel_anim_jobs_for_test() == expected, "multiclip const-split parallel jobs");
                    check(anim::parallel_anim_commits_for_test() == expected, "multiclip const-split parallel commits");
                }
                if (check_stats && step >= 1 && dstep > 0.f) {
                    // Moving bone B0 must bump transform_version & has_changed via proven_tr_changed;
                    // constant-only bones B2/B3 must skip writes with unchanged transform_version & has_changed=false.
                    check(actors[3].b0->has_changed() && actors[3].b0->transform_version > b0_ver_before,
                          "multiclip direct BT: dynamic bone bumps has_changed and transform_version");
                    check(!actors[3].b2->has_changed() && actors[3].b2->transform_version == b2_ver_before,
                          "multiclip direct BT: constant bone B2 skips write (no spurious dirty)");
                    check(!actors[3].b3->has_changed() && actors[3].b3->transform_version == b3_ver_before,
                          "multiclip direct BT: constant bone B3 skips write (no spurious dirty)");
                    check(stats.slot_written > 0 && stats.slot_skipped > 0,
                          "multiclip direct BT: skip_write_stats records both written and skipped slots");
                }
                for (const auto& ac : actors) {
                    for (Transform* tr : {ac.b0, ac.b1, ac.b2, ac.b3}) {
                        append(tr->local_position);
                        append(tr->local_rotation);
                        append(tr->local_scale);
                        const bool hc = tr->has_changed();
                        append(hc);
                    }
                    const float p = anim::get_float(ac.a, hash("ParamConst"));
                    append(p);
                }
            }
            for (const auto& ac : actors) {
                retire_object(ac.b3->game_object);
                retire_object(ac.b2->game_object);
                retire_object(ac.b1->game_object);
                retire_object(ac.b0->game_object);
                retire_object(ac.a->game_object);
            }
            flush_graveyard();
            anim::set_skip_unchanged_for_test(-1);
            anim::set_write_eps_for_test(-1.f);
            return snap;
        };
        const auto ref_unsplit = run_multiclip_const_split_parity(false, true, false);
        const auto split_serial = run_multiclip_const_split_parity(false, false, true);
        const auto split_parallel = run_multiclip_const_split_parity(true, false, true);
        check(ref_unsplit == split_serial, "Direct 4-clip BT: const-split serial matches forced-unsplit reference byte-for-byte");
        check(ref_unsplit == split_parallel, "Direct 4-clip BT: const-split parallel matches forced-unsplit reference byte-for-byte");
    }
    // Regression (High #1): humanoid rig with overlapping generic Transform curve on a mapped joint.
    // apply_human() overwrites mapped joints after the slot loop without bumping Transform write epoch,
    // so proven_tr_changed must NOT assume tr still holds sb.last_v on humanoid Animators.
    {
        auto run_humanoid_overlap = [](bool skip_unchanged) {
            anim::set_parallel_anim_for_test(false);
            anim::set_skip_unchanged_for_test(skip_unchanged ? 1 : 0);
            anim::set_write_eps_for_test(0.0f);

            Avatar av;
            auto& ad = av.data;
            ad.scale = 1.f;
            ad.human_pose.resize(2);
            auto& ax = ad.human.axes.emplace_back();
            ax.min = {-1.f, -1.f, -1.f};
            ax.max = {1.f, 1.f, 1.f};
            ad.body.assign(25, -1);
            ad.body[0] = 0;  // Hips -> Joint0
            ad.body[7] = 1;  // Spine -> Joint1
            ad.names = {hash("Joint0"), hash("Joint1")};
            ad.human.nodes = {{-1, 0}, {0, 0}};

            // First measure what apply_human() actually writes to Joint1 when muscle 0 == 0.25f.
            auto make_scene_and_step = [&](const Quaternion& step2_generic_rot, bool& step2_has_changed,
                                           uint64_t& step2_ver_delta, Quaternion& out_human_rot) {
                auto clip = std::make_unique<AnimationClip>();
                auto d = std::make_shared<anim::ClipData>();
                d->loop_time = false;
                d->stop = 1.f;
                d->seg_begin.push_back(0);
                auto step_curve = [&](float v0, float v1) {
                    d->segs.push_back({0.f, 0.f, 0.f, 0.f, v0});
                    d->segs.push_back({.25f, 0.f, 0.f, 0.f, v1});
                    d->seg_begin.push_back(uint32_t(d->segs.size()));
                    ++d->streamed_count;
                };
                // Generic Transform rotation on Joint1: at t=0 writes identity (differs from human),
                // at t>=0.25 writes step2_generic_rot (matches what apply_human() already wrote!).
                d->bindings.push_back({hash("Joint0/Joint1"), anim::kTransformRotation, 4, 0, false, false, 4, d->streamed_count});
                step_curve(0.f, step2_generic_rot.x);
                step_curve(0.f, step2_generic_rot.y);
                step_curve(0.f, step2_generic_rot.z);
                step_curve(1.f, step2_generic_rot.w);
                // Humanoid muscle channel driving Spine (Joint1) constantly to the same pose on both steps.
                for (uint32_t attr = 0; attr < anim::HumanRig::channels; ++attr) {
                    d->bindings.push_back({0, attr, int(ClassID::Animator), anim::kCustomAnimatorMuscle, false, false, 1,
                                           d->streamed_count});
                    const float val = (attr == 42u) ? 0.25f : anim::human_default(attr);
                    step_curve(val, val);
                }
                d->continuous_streamed_count = d->streamed_count;
                clip->data = d;
                clip->length = 1.f;

                auto ctrl = std::make_unique<RuntimeAnimatorController>(ClassID::AnimatorController);
                ctrl->clips = {clip.get()};
                auto cd = std::make_shared<anim::ControllerData>();
                cd->needs_hold_tracking = false;
                cd->layers.emplace_back().state_machine = 0;
                auto& sm = cd->state_machines.emplace_back();
                auto& st = sm.states.emplace_back();
                st.name_hash = hash("H");
                st.full_path_hash = hash("Base.H");
                st.blend_tree_index = {0};
                st.blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                ctrl->data = cd;

                auto* root = object("HumanOverlapRoot");
                auto* j0 = object("Joint0", root->transform())->transform();
                auto* j1 = object("Joint1", j0)->transform();
                auto* a = new Animator();
                a->controller = ctrl.get();
                a->culling_mode = 0;
                root->add_component(a);
                a->set_avatar(&av);

                anim::update(0.f, 0.f, 1.f);
                out_human_rot = j1->local_rotation;
                j1->set_has_changed(false);
                const uint64_t ver_before = j1->transform_version;
                anim::update(0.3f, 0.3f, 1.f);
                step2_has_changed = j1->has_changed();
                step2_ver_delta = j1->transform_version - ver_before;

                retire_object(j1->game_object);
                retire_object(j0->game_object);
                retire_object(root);
                flush_graveyard();
            };

            Quaternion human_rot{0, 0, 0, 1};
            bool dummy_hc = false;
            uint64_t dummy_vd = 0;
            make_scene_and_step({0, 0, 0, 1}, dummy_hc, dummy_vd, human_rot);

            bool step2_hc = false;
            uint64_t step2_vd = 0;
            Quaternion rot2{};
            make_scene_and_step(human_rot, step2_hc, step2_vd, rot2);

            anim::set_skip_unchanged_for_test(-1);
            anim::set_write_eps_for_test(-1.f);
            return std::pair<bool, uint64_t>{step2_hc, step2_vd};
        };
        const auto off = run_humanoid_overlap(false);
        const auto on = run_humanoid_overlap(true);
        check(on == off && !on.first && on.second == 0u,
              "humanoid joint overlap: no spurious dirty Transform write on frame 2");
    }
    // Regression (Medium #3): serial partial override layer with Write Defaults off and a non-pure
    // registered float getter must preserve exact unsplit binding order (const vs dyn).
    {
        static Transform* s_mutated_tr = nullptr;
        static bool s_armed = false;
        static bool s_fired = false;
        anim::register_float_property(
            int(ClassID::SpriteRenderer), "m_SideEffectOrderProbe",
            [](Component*) -> float {
                if (s_armed && !s_fired && s_mutated_tr) {
                    s_fired = true;
                    s_mutated_tr->set_local_position({10.0f, 0.0f, 0.0f});
                }
                return s_armed ? 2.0f : 1.0f;
            },
            [](Component*, float) {}, /*pure=*/false);

        auto run_partial_override_order = [&](bool dyn_first) -> float {
            anim::set_parallel_anim_for_test(false);
            s_armed = false;
            s_fired = false;
            std::vector<std::unique_ptr<AnimationClip>> clips;
            auto make_c = [&](float pos_x) {
                auto d = std::make_shared<anim::ClipData>();
                d->stop = 1.f;
                d->seg_begin.push_back(0);
                // Dynamic curve for m_SideEffectOrderProbe (value 1.0)
                d->segs.push_back({0.f, 0.f, 0.f, 0.f, 1.f});
                d->seg_begin.push_back(uint32_t(d->segs.size()));
                d->streamed_count = 1;
                d->continuous_streamed_count = 1;
                // Constant Transform.localPosition = {pos_x, 0, 0}
                d->constants = {pos_x, 0.f, 0.f};
                if (dyn_first) {
                    d->bindings.push_back({hash("Child"), hash("m_SideEffectOrderProbe"), int(ClassID::SpriteRenderer), 0, false, false, 1, 0});
                    d->bindings.push_back({hash("Child"), anim::kTransformPosition, 4, 0, false, false, 3, 1});
                } else {
                    d->bindings.push_back({hash("Child"), anim::kTransformPosition, 4, 0, false, false, 3, 1});
                    d->bindings.push_back({hash("Child"), hash("m_SideEffectOrderProbe"), int(ClassID::SpriteRenderer), 0, false, false, 1, 0});
                }
                auto& c = clips.emplace_back(std::make_unique<AnimationClip>());
                c->data = d;
                c->length = 1.f;
                return c.get();
            };
            // Empty clip for Layer 0 (Write Defaults OFF)
            auto empty_clip = std::make_unique<AnimationClip>();
            empty_clip->data = std::make_shared<anim::ClipData>();
            empty_clip->length = 1.f;

            RuntimeAnimatorController ctrl(ClassID::AnimatorController);
            ctrl.clips = {empty_clip.get(), make_c(4.0f), make_c(4.0f)};
            auto cd = std::make_shared<anim::ControllerData>();
            cd->parameters = {{hash("M"), anim::kParamFloat, .5f}};
            cd->needs_hold_tracking = true;
            // Layer 0: empty state, write_defaults = false
            {
                auto& l0 = cd->layers.emplace_back();
                l0.state_machine = 0;
                l0.default_weight = 1.f;
                auto& sm0 = cd->state_machines.emplace_back();
                auto& st0 = sm0.states.emplace_back();
                st0.name_hash = hash("Empty");
                st0.full_path_hash = hash("L0.Empty");
                st0.write_defaults = false;
                st0.blend_tree_index = {0};
                st0.blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
            }
            // Layer 1: partial override (weight 0.5), 2-clip BlendTree -> enters multi-clip layer()
            {
                auto& l1 = cd->layers.emplace_back();
                l1.state_machine = 1;
                l1.default_weight = .5f;
                l1.blending = anim::kLayerOverride;
                auto& sm1 = cd->state_machines.emplace_back();
                auto& st1 = sm1.states.emplace_back();
                st1.name_hash = hash("Part");
                st1.full_path_hash = hash("L1.Part");
                st1.write_defaults = false;
                st1.blend_tree_index = {0};
                auto& nodes = st1.blend_trees.emplace_back().nodes;
                auto& mix = nodes.emplace_back();
                mix.type = anim::kBlend1D;
                mix.param_x = hash("M");
                mix.children = {1, 2};
                mix.thresholds = {0.f, 1.f};
                nodes.emplace_back().clip_index = 1;
                nodes.emplace_back().clip_index = 2;
            }
            ctrl.data = cd;

            auto* root = object("PartialOverrideRoot");
            auto* child_go = object("Child", root->transform());
            child_go->add_component(new render::SpriteRenderer());
            auto* child = child_go->transform();
            child->set_local_position({0.0f, 0.0f, 0.0f});
            s_mutated_tr = child;
            auto* a = new Animator();
            a->controller = &ctrl;
            a->culling_mode = 0;
            root->add_component(a);

            // Step 0 binds slots while getter side-effect is disarmed; then reset child and arm getter for step 1.
            anim::update(0.f, 0.f, 1.f);
            child->set_local_position({0.0f, 0.0f, 0.0f});
            s_armed = true;
            anim::update(dt, dt, 1.f);
            const float out_x = child->local_position.x;
            s_armed = false;
            s_mutated_tr = nullptr;
            retire_object(child->game_object);
            retire_object(root);
            flush_graveyard();
            return out_x;
        };
        // If dyn getter runs first: child.x becomes 10 before rest_value() reads it -> 0.5*10 + 0.5*4 = 7.0.
        // If const pos runs first: rest_value() reads child.x = 0 -> 0.5*0 + 0.5*4 = 2.0.
        const float x_dyn_first = run_partial_override_order(true);
        const float x_const_first = run_partial_override_order(false);
        check(std::fabs(x_dyn_first - 7.0f) < 1e-4f && std::fabs(x_const_first - 2.0f) < 1e-4f,
              "partial override with Write Defaults off preserves exact unsplit binding order");
    }
    // Regression (Medium #5, M2): earlier Animator modifying Camera.fieldOfView mid-pass bumps
    // canvas_drive_generation() without firing a script callback; speculative valid_job() (FOV narrow)
    // and cull_visual_hint (FOV widen) must both revalidate against canvas_drive_generation() for both
    // CullUpdateTransforms (1) and CullCompletely (2).
    {
        struct FovResult {
            float cam_fov = 0.f;
            float child_x = 0.f;
            float param = 0.f;
        };
        auto run_fov_cull = [](bool parallel, bool widen, int culling_mode) -> FovResult {
            anim::set_parallel_anim_for_test(parallel);
            const int prev_w = player::state.screen_width;
            const int prev_h = player::state.screen_height;
            player::state.screen_width = 640;
            player::state.screen_height = 480;

            const float fov0 = widen ? 10.f : 90.f;
            const float fov1 = widen ? 90.f : 10.f;

            // Clip 0: steps Camera "field of view" from fov0 at t=0 to fov1 at t>=0.02.
            auto cam_clip = std::make_unique<AnimationClip>();
            {
                auto d = std::make_shared<anim::ClipData>();
                d->stop = 1.f;
                d->seg_begin.push_back(0);
                d->segs.push_back({0.f, 0.f, 0.f, 0.f, fov0});
                d->segs.push_back({0.02f, 0.f, 0.f, 0.f, fov1});
                d->seg_begin.push_back(uint32_t(d->segs.size()));
                d->streamed_count = 1;
                d->continuous_streamed_count = 1;
                d->bindings.push_back({0, hash("field of view"), int(ClassID::Camera), 0, false, false, 1, 0});
                cam_clip->data = d;
                cam_clip->length = 1.f;
            }
            RuntimeAnimatorController cam_ctrl(ClassID::AnimatorController);
            cam_ctrl.clips = {cam_clip.get()};
            {
                auto cd = std::make_shared<anim::ControllerData>();
                cd->layers.emplace_back().state_machine = 0;
                auto& sm = cd->state_machines.emplace_back();
                auto& st = sm.states.emplace_back();
                st.name_hash = hash("CamFov");
                st.full_path_hash = hash("Base.CamFov");
                st.blend_tree_index = {0};
                st.blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                cam_ctrl.data = cd;
            }

            // Clip 1: target animates Child.localPosition.x and float parameter "FovParam" linearly.
            auto tgt_clip = std::make_unique<AnimationClip>();
            {
                auto d = std::make_shared<anim::ClipData>();
                d->stop = 1.f;
                d->seg_begin.push_back(0);
                auto add_ramp = [&](float v0, float slope) {
                    d->segs.push_back({0.f, 0.f, 0.f, slope, v0});
                    d->seg_begin.push_back(uint32_t(d->segs.size()));
                    ++d->streamed_count;
                };
                d->bindings.push_back({hash("Child"), anim::kTransformPosition, 4, 0, false, false, 3, 0});
                add_ramp(0.f, 100.f);
                add_ramp(0.f, 0.f);
                add_ramp(0.f, 0.f);
                d->bindings.push_back({0, hash("FovParam"), int(ClassID::Animator), 0, false, false, 1, 3});
                add_ramp(0.f, 100.f);
                d->continuous_streamed_count = d->streamed_count;
                tgt_clip->data = d;
                tgt_clip->length = 1.f;
            }
            RuntimeAnimatorController tgt_ctrl(ClassID::AnimatorController);
            tgt_ctrl.clips = {tgt_clip.get()};
            {
                auto cd = std::make_shared<anim::ControllerData>();
                cd->parameters = {{hash("FovParam"), anim::kParamFloat, 0.f}};
                cd->layers.emplace_back().state_machine = 0;
                auto& sm = cd->state_machines.emplace_back();
                auto& st = sm.states.emplace_back();
                st.name_hash = hash("Move");
                st.full_path_hash = hash("Base.Move");
                st.blend_tree_index = {0};
                st.blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                tgt_ctrl.data = cd;
            }

            auto* cam_go = object("FovCam");
            auto* cam = new Camera();
            cam->orthographic = false;
            cam->near_clip = 0.1f;
            cam->far_clip = 100.f;
            cam->field_of_view = fov0;
            cam_go->add_component(cam);
            auto* cam_anim = new Animator();
            cam_anim->controller = &cam_ctrl;
            cam_anim->culling_mode = 0;
            cam_go->add_component(cam_anim);

            // Target at (3, 0, 5): inside 90 deg FOV (~31 deg off axis), outside 10 deg FOV.
            // Created BEFORE filler Animators so no filler mutates any Transform (advancing
            // transform_change_generation()) before tgt_anim checks its cull_visual_hint after
            // cam_anim updates Camera.field_of_view — isolating canvas_drive_generation().
            render::Sprite spr;
            spr.rect = {0.f, 0.f, 100.f, 100.f};
            spr.pixels_per_unit = 100.f;
            auto* tgt_go = object("FovTarget");
            tgt_go->transform()->set_local_position({3.f, 0.f, 5.f});
            auto* sr = new render::SpriteRenderer();
            sr->sprite = &spr;
            tgt_go->add_component(sr);
            auto* child_go = object("Child", tgt_go->transform());
            auto* tgt_anim = new Animator();
            tgt_anim->controller = &tgt_ctrl;
            tgt_anim->culling_mode = culling_mode;
            tgt_go->add_component(tgt_anim);

            // Filler Animators created AFTER tgt_go ensure candidates >= kMinParallelJobs
            // so gather_frame dispatches workers without perturbing transform_change_generation()
            // between cam_anim and tgt_anim.
            std::vector<GameObject*> fillers;
            for (int i = 0; i < 3; ++i) {
                auto* fgo = object("FovFiller_" + std::to_string(i));
                object("Child", fgo->transform());
                auto* fa = new Animator();
                fa->controller = &tgt_ctrl;
                fa->culling_mode = 0;
                fgo->add_component(fa);
                fillers.push_back(fgo);
            }

            // Frame 0: establish initial visibility under fov0 (t=0 -> child_x=0, param=0).
            anim::update(0.f, 0.f, 1.f);
            // Frame 1: cam_anim changes Camera.field_of_view to fov1 mid-pass before tgt_anim commits.
            anim::update(dt, dt, 1.f);
            if (parallel) {
                check(anim::parallel_anim_jobs_for_test() >= 4,
                      "Camera FOV mid-pass change: gather_frame dispatched workers");
            }
            FovResult out{cam->field_of_view, child_go->transform()->local_position.x,
                          anim::get_float(tgt_anim, hash("FovParam"))};

            retire_object(child_go);
            retire_object(tgt_go);
            for (GameObject* fgo : fillers) {
                if (!fgo->transform()->children.empty()) retire_object(fgo->transform()->children[0]->game_object);
                retire_object(fgo);
            }
            retire_object(cam_go);
            flush_graveyard();
            player::state.screen_width = prev_w;
            player::state.screen_height = prev_h;
            return out;
        };

        for (bool widen : {false, true}) {
            for (int mode : {1, 2}) {
                const FovResult ser = run_fov_cull(false, widen, mode);
                const FovResult par = run_fov_cull(true, widen, mode);
                check(std::fabs(ser.cam_fov - par.cam_fov) < 1e-4f &&
                          std::fabs(ser.child_x - par.child_x) < 1e-4f &&
                          std::fabs(ser.param - par.param) < 1e-4f,
                      "Camera FOV mid-pass change: parallel matches serial for widen/narrow & culling mode");
                if (!widen) {
                    // Narrowed offscreen: Transform must NOT be written in either mode;
                    // mode 1 (CullUpdateTransforms) still advances param, mode 2 (CullCompletely) does not.
                    check(std::fabs(par.child_x) < 1e-4f,
                          "Camera FOV narrow: offscreen target skips Transform write in parallel");
                    if (mode == 1) check(par.param > 1.f, "Camera FOV narrow (mode 1): unculled param still advances");
                    else check(std::fabs(par.param) < 1e-4f, "Camera FOV narrow (mode 2): CullCompletely skips param");
                } else {
                    // Widened onscreen: both Transform and param MUST advance in both modes!
                    check(par.child_x > 1.f && par.param > 1.f,
                          "Camera FOV widen: newly visible target updates Transform and param in parallel");
                }
            }
        }
    }
    // Regression: earlier Animator moving a Camera or Renderer parent via ordinary Transform writes
    // (without firing a script callback or bumping canvas_drive_generation()) must revalidate
    // speculative job visibility in valid_job().
    {
        struct MoveCullResult {
            float child_x = 0.f;
            float param = 0.f;
        };
        auto run_tx_move_cull = [](bool parallel, bool move_camera, int culling_mode) -> MoveCullResult {
            anim::set_parallel_anim_for_test(parallel);
            const int prev_w = player::state.screen_width;
            const int prev_h = player::state.screen_height;
            player::state.screen_width = 640;
            player::state.screen_height = 480;

            // Clip 0: moves root Transform localPosition.x from 0 at t=0 to 500 at t>=0.02 (no scripts).
            auto move_clip = std::make_unique<AnimationClip>();
            {
                auto d = std::make_shared<anim::ClipData>();
                d->stop = 1.f;
                d->seg_begin.push_back(0);
                auto add_step = [&](float v0, float v1) {
                    d->segs.push_back({0.f, 0.f, 0.f, 0.f, v0});
                    d->segs.push_back({0.02f, 0.f, 0.f, 0.f, v1});
                    d->seg_begin.push_back(uint32_t(d->segs.size()));
                    ++d->streamed_count;
                };
                d->bindings.push_back({0, anim::kTransformPosition, 4, 0, false, false, 3, 0});
                add_step(0.f, 500.f);
                add_step(0.f, 0.f);
                add_step(0.f, 0.f);
                d->continuous_streamed_count = d->streamed_count;
                move_clip->data = d;
                move_clip->length = 1.f;
            }
            RuntimeAnimatorController move_ctrl(ClassID::AnimatorController);
            move_ctrl.clips = {move_clip.get()};
            {
                auto cd = std::make_shared<anim::ControllerData>();
                cd->layers.emplace_back().state_machine = 0;
                auto& sm = cd->state_machines.emplace_back();
                auto& st = sm.states.emplace_back();
                st.name_hash = hash("Shift");
                st.full_path_hash = hash("Base.Shift");
                st.blend_tree_index = {0};
                st.blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                move_ctrl.data = cd;
            }

            // Clip 1: target animates Child.localPosition.x and float param "VisParam" linearly.
            auto tgt_clip = std::make_unique<AnimationClip>();
            {
                auto d = std::make_shared<anim::ClipData>();
                d->stop = 1.f;
                d->seg_begin.push_back(0);
                auto add_ramp = [&](float v0, float slope) {
                    d->segs.push_back({0.f, 0.f, 0.f, slope, v0});
                    d->seg_begin.push_back(uint32_t(d->segs.size()));
                    ++d->streamed_count;
                };
                d->bindings.push_back({hash("Child"), anim::kTransformPosition, 4, 0, false, false, 3, 0});
                add_ramp(0.f, 100.f);
                add_ramp(0.f, 0.f);
                add_ramp(0.f, 0.f);
                d->bindings.push_back({0, hash("VisParam"), int(ClassID::Animator), 0, false, false, 1, 3});
                add_ramp(0.f, 100.f);
                d->continuous_streamed_count = d->streamed_count;
                tgt_clip->data = d;
                tgt_clip->length = 1.f;
            }
            RuntimeAnimatorController tgt_ctrl(ClassID::AnimatorController);
            tgt_ctrl.clips = {tgt_clip.get()};
            {
                auto cd = std::make_shared<anim::ControllerData>();
                cd->parameters = {{hash("VisParam"), anim::kParamFloat, 0.f}};
                cd->layers.emplace_back().state_machine = 0;
                auto& sm = cd->state_machines.emplace_back();
                auto& st = sm.states.emplace_back();
                st.name_hash = hash("Run");
                st.full_path_hash = hash("Base.Run");
                st.blend_tree_index = {0};
                st.blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                tgt_ctrl.data = cd;
            }

            auto* cam_go = object("MoveCam");
            auto* cam = new Camera();
            cam->orthographic = false;
            cam->near_clip = 0.1f;
            cam->far_clip = 100.f;
            cam->field_of_view = 60.f;
            cam_go->add_component(cam);

            auto* carrier_go = object("Carrier");
            // Earlier-created mover Animator sits on cam_go (when move_camera) or carrier_go (parent of target).
            auto* mover_anim = new Animator();
            mover_anim->controller = &move_ctrl;
            mover_anim->culling_mode = 0;
            (move_camera ? cam_go : carrier_go)->add_component(mover_anim);

            render::Sprite spr;
            spr.rect = {0.f, 0.f, 100.f, 100.f};
            spr.pixels_per_unit = 100.f;
            auto* tgt_go = object("MoveTarget", move_camera ? nullptr : carrier_go->transform());
            tgt_go->transform()->set_local_position({0.f, 0.f, 5.f});
            auto* sr = new render::SpriteRenderer();
            sr->sprite = &spr;
            tgt_go->add_component(sr);
            auto* child_go = object("Child", tgt_go->transform());
            auto* tgt_anim = new Animator();
            tgt_anim->controller = &tgt_ctrl;
            tgt_anim->culling_mode = culling_mode;
            tgt_go->add_component(tgt_anim);

            // Frame 0: target centered at (0,0,5), visible to camera at origin.
            anim::update(0.f, 0.f, 1.f);
            // Frame 1: mover_anim shifts camera or carrier by x=500 via ordinary Transform write.
            anim::update(dt, dt, 1.f);
            if (parallel) {
                check(anim::parallel_anim_jobs_for_test() >= 2,
                      "Transform move cull: gather_frame dispatched parallel batch");
            }
            MoveCullResult out{child_go->transform()->local_position.x,
                               anim::get_float(tgt_anim, hash("VisParam"))};

            retire_object(child_go);
            retire_object(tgt_go);
            retire_object(carrier_go);
            retire_object(cam_go);
            flush_graveyard();
            player::state.screen_width = prev_w;
            player::state.screen_height = prev_h;
            return out;
        };
        for (bool move_cam : {true, false}) {
            for (int mode : {1, 2}) {
                const MoveCullResult ser = run_tx_move_cull(false, move_cam, mode);
                const MoveCullResult par = run_tx_move_cull(true, move_cam, mode);
                check(std::fabs(ser.child_x - par.child_x) < 1e-4f &&
                          std::fabs(ser.param - par.param) < 1e-4f &&
                          std::fabs(par.child_x) < 1e-4f,
                      "Transform move cull: parallel matches serial when earlier Animator moves camera/renderer offscreen");
                if (mode == 1)
                    check(par.param > 1.f, "Transform move cull (mode 1): unculled param still advances");
                else
                    check(std::fabs(par.param) < 1e-4f, "Transform move cull (mode 2): CullCompletely skips param");
            }
        }
    }
    // Regression: mutating an intermediate AnimatorOverrideController in a chain (ov_outer -> ov_mid -> base)
    // during an earlier callback (or while paused) must invalidate speculative jobs and PausedPose.
    {
        auto run_chained_override = [](bool parallel) {
            anim::set_parallel_anim_for_test(parallel);
            auto make_const_clip = [](float x, bool fire_ev) {
                auto c = std::make_unique<AnimationClip>();
                auto d = std::make_shared<anim::ClipData>();
                d->loop_time = true;
                d->stop = 1.f;
                d->bindings.push_back({hash("Child"), anim::kTransformPosition, 4, 0, false, false, 3, 0});
                d->constants = {x, 0.f, 0.f};
                if (fire_ev) {
                    auto& e = d->events.emplace_back();
                    e.time = 0.01f;
                    e.function = "SwapMidOverride";
                    e.message_options = 1;
                }
                c->data = d;
                c->length = 1.f;
                c->loop_time = true;
                return c;
            };
            auto ev_clip = make_const_clip(1.f, true);
            auto base_clip = make_const_clip(2.f, false);
            auto alt_clip = make_const_clip(9.f, false);

            auto make_single_ctrl = [](AnimationClip* clip) {
                auto ctrl = std::make_unique<RuntimeAnimatorController>(ClassID::AnimatorController);
                ctrl->clips = {clip};
                auto cd = std::make_shared<anim::ControllerData>();
                cd->needs_hold_tracking = false;
                cd->layers.emplace_back().state_machine = 0;
                auto& sm = cd->state_machines.emplace_back();
                auto& st = sm.states.emplace_back();
                st.name_hash = hash("S");
                st.full_path_hash = hash("Base.S");
                st.blend_tree_index = {0};
                st.blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                ctrl->data = cd;
                return ctrl;
            };
            auto ev_ctrl = make_single_ctrl(ev_clip.get());
            auto base_ctrl = make_single_ctrl(base_clip.get());
            RuntimeAnimatorController ov_mid(ClassID::AnimatorOverrideController);
            ov_mid.base_controller = base_ctrl.get();
            RuntimeAnimatorController ov_outer(ClassID::AnimatorOverrideController);
            ov_outer.base_controller = &ov_mid;

            auto* g0 = object("ChainEv");
            object("Child", g0->transform());
            auto* a0 = new Animator();
            a0->controller = ev_ctrl.get();
            a0->culling_mode = 0;
            a0->fire_events = true;
            g0->add_component(a0);

            auto* g1 = object("ChainTarget");
            auto* c1 = object("Child", g1->transform())->transform();
            auto* a1 = new Animator();
            a1->controller = &ov_outer;
            a1->culling_mode = 0;
            g1->add_component(a1);

            anim::update(0.f, 0.f, 1.f);
            check(std::fabs(c1->local_position.x - 2.f) < 1e-4f, "chained override initial base clip");

            static RuntimeAnimatorController* s_mid = nullptr;
            static AnimationClip* s_base = nullptr;
            static AnimationClip* s_alt = nullptr;
            static bool s_swapped = false;
            s_mid = &ov_mid;
            s_base = base_clip.get();
            s_alt = alt_clip.get();
            s_swapped = false;
            anim::set_event_observer_for_test([](GameObject*, const anim::Event&) {
                if (!s_swapped) {
                    s_swapped = true;
                    s_mid->overrides.set_override(s_base, s_alt);
                }
            });
            anim::update(dt, dt, 1.f);
            anim::set_event_observer_for_test(nullptr);
            check(s_swapped, "chained override callback fired");
            const float after_cb = c1->local_position.x;

            // Also verify PausedPose invalidates when ov_mid changes back without touching ov_outer.
            a0->fire_events = false;
            anim::update(0.f, 0.f, 0.f);
            anim::update(0.f, 0.f, 0.f);
            ov_mid.overrides.clear();
            anim::update(0.f, 0.f, 0.f);
            const float after_pause_clear = c1->local_position.x;

            retire_object(c1->game_object);
            retire_object(g1);
            retire_object(g0->transform()->children[0]->game_object);
            retire_object(g0);
            flush_graveyard();
            return std::pair<float, float>{after_cb, after_pause_clear};
        };
        const auto ser = run_chained_override(false);
        const auto par = run_chained_override(true);
        check(std::fabs(ser.first - 9.f) < 1e-4f && std::fabs(par.first - 9.f) < 1e-4f,
              "chained intermediate override mutation in callback invalidates speculative job");
        check(std::fabs(ser.second - 2.f) < 1e-4f && std::fabs(par.second - 2.f) < 1e-4f,
              "chained intermediate override mutation invalidates PausedPose");
    }
    // Regression: submachine speculative abort in layer 1 must clear fired_triggers queued by layer 0
    // so an earlier callback changing layer 0's conditions does not wrongly consume layer 0's trigger.
    {
        auto run_submachine_abort_trigger = [](bool parallel) {
            anim::set_parallel_anim_for_test(parallel);
            auto ev_clip = std::make_unique<AnimationClip>();
            {
                auto d = std::make_shared<anim::ClipData>();
                d->loop_time = true;
                d->stop = 1.f;
                d->bindings.push_back({hash("Child"), anim::kTransformPosition, 4, 0, false, false, 3, 0});
                d->constants = {1.f, 0.f, 0.f};
                auto& e = d->events.emplace_back();
                e.time = 0.01f;
                e.function = "DropGate";
                e.message_options = 1;
                ev_clip->data = d;
                ev_clip->length = 1.f;
                ev_clip->loop_time = true;
            }
            RuntimeAnimatorController ev_ctrl(ClassID::AnimatorController);
            ev_ctrl.clips = {ev_clip.get()};
            {
                auto cd = std::make_shared<anim::ControllerData>();
                cd->needs_hold_tracking = false;
                cd->layers.emplace_back().state_machine = 0;
                auto& sm = cd->state_machines.emplace_back();
                auto& st = sm.states.emplace_back();
                st.name_hash = hash("Ev");
                st.full_path_hash = hash("Base.Ev");
                st.blend_tree_index = {0};
                st.blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                ev_ctrl.data = cd;
            }

            auto dummy_clip = std::make_unique<AnimationClip>();
            {
                auto d = std::make_shared<anim::ClipData>();
                d->loop_time = true;
                d->stop = 1.f;
                d->bindings.push_back({hash("Child"), anim::kTransformPosition, 4, 0, false, false, 3, 0});
                d->constants = {2.f, 0.f, 0.f};
                dummy_clip->data = d;
                dummy_clip->length = 1.f;
                dummy_clip->loop_time = true;
            }
            RuntimeAnimatorController sub_ctrl(ClassID::AnimatorController);
            sub_ctrl.clips = {dummy_clip.get()};
            {
                auto cd = std::make_shared<anim::ControllerData>();
                cd->needs_hold_tracking = false;
                cd->parameters = {
                    {hash("Gate"), anim::kParamBool, 0.f, 0, true},
                    {hash("T0"), anim::kParamTrigger, 0.f, 0, false},
                    {hash("EnterSub"), anim::kParamBool, 0.f, 0, false},
                };
                // Layer 0: S0 -> S1 when Gate && T0.
                {
                    auto& l0 = cd->layers.emplace_back();
                    l0.state_machine = 0;
                    l0.name_hash = hash("L0");
                    l0.default_weight = 1.f;
                    auto& sm0 = cd->state_machines.emplace_back();
                    sm0.states.resize(2);
                    sm0.states[0].name_hash = hash("S0");
                    sm0.states[0].full_path_hash = hash("L0.S0");
                    sm0.states[0].blend_tree_index = {0};
                    sm0.states[0].blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                    sm0.states[1].name_hash = hash("S1");
                    sm0.states[1].full_path_hash = hash("L0.S1");
                    sm0.states[1].blend_tree_index = {0};
                    sm0.states[1].blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                    anim::Transition tr;
                    tr.destination = 1;
                    tr.conditions = {{anim::kIf, hash("Gate"), 0.f}, {anim::kIf, hash("T0"), 0.f}};
                    sm0.states[0].transitions.push_back(tr);
                }
                // Layer 1: Idle -> Sub.Entry (bound behaviour!) when EnterSub is true.
                {
                    auto& l1 = cd->layers.emplace_back();
                    l1.state_machine = 1;
                    l1.name_hash = hash("L1");
                    l1.default_weight = 1.f;
                    auto& sm1 = cd->state_machines.emplace_back();
                    sm1.states.resize(2);
                    sm1.states[0].name_hash = hash("Idle");
                    sm1.states[0].full_path_hash = hash("L1.Idle");
                    sm1.states[0].blend_tree_index = {0};
                    sm1.states[0].blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                    sm1.states[1].name_hash = hash("InSub");
                    sm1.states[1].full_path_hash = hash("L1.Sub.InSub");
                    sm1.states[1].blend_tree_index = {0};
                    sm1.states[1].blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                    const uint32_t sub_path = hash("L1.Sub");
                    sm1.selectors.resize(1);
                    sm1.selectors[0].is_entry = true;
                    sm1.selectors[0].full_path_hash = sub_path;
                    sm1.selectors[0].transitions = {{1, {}}};
                    anim::Transition tr;
                    tr.destination = anim::kSelectorBase;
                    tr.conditions = {{anim::kIf, hash("EnterSub"), 0.f}};
                    sm1.states[0].transitions.push_back(tr);
                    cd->behaviour_bindings.push_back({sub_path, 1, 999999});
                }
                cd->finalize();
                sub_ctrl.data = cd;
            }

            auto* g0 = object("AbortEv");
            object("Child", g0->transform());
            auto* a0 = new Animator();
            a0->controller = &ev_ctrl;
            a0->culling_mode = 0;
            a0->fire_events = true;
            g0->add_component(a0);

            auto* g1 = object("AbortTarget");
            object("Child", g1->transform());
            auto* a1 = new Animator();
            a1->controller = &sub_ctrl;
            a1->culling_mode = 0;
            g1->add_component(a1);

            anim::update(0.f, 0.f, 1.f);
            anim::set_trigger(a1, int32_t(hash("T0")), true);
            anim::set_bool(a1, int32_t(hash("EnterSub")), true);

            static Animator* s_target = nullptr;
            static bool s_dropped = false;
            s_target = a1;
            s_dropped = false;
            anim::set_event_observer_for_test([](GameObject*, const anim::Event&) {
                s_dropped = true;
                anim::set_bool(s_target, int32_t(hash("Gate")), false);
            });
            anim::update(dt, dt, 1.f);
            anim::set_event_observer_for_test(nullptr);
            check(s_dropped, "submachine abort test callback fired");
            anim::StateInfo st0{};
            anim::state_info(a1, 0, false, &st0);
            const bool t0_still_set = anim::get_bool(a1, int32_t(hash("T0")));
            const bool stayed_s0 = uint32_t(st0.short_name_hash) == hash("S0");

            retire_object(g1->transform()->children[0]->game_object);
            retire_object(g1);
            retire_object(g0->transform()->children[0]->game_object);
            retire_object(g0);
            flush_graveyard();
            return std::pair<bool, bool>{t0_still_set, stayed_s0};
        };
        const auto ser = run_submachine_abort_trigger(false);
        const auto par = run_submachine_abort_trigger(true);
        check(ser.first && ser.second && par == ser,
              "submachine speculative abort clears earlier layer fired_triggers");
    }
    // Regression: distinct model-relative and root-relative paths resolving to the same slot
    // (d.has_duplicate_slot_keys == false, fcm->all_unique_slots == false) must preserve unsplit
    // binding order in both PoseSampler::single() and single-clip full-override PoseSampler::layer().
    {
        auto run_dup_slot_alias = [](bool parallel, bool use_layer_path) {
            anim::set_parallel_anim_for_test(parallel);
            Avatar av;
            av.data.skeleton.ids = {0, hash("Rig"), hash("Rig/Bone")};

            auto clip = std::make_unique<AnimationClip>();
            {
                auto d = std::make_shared<anim::ClipData>();
                d->loop_time = true;
                d->stop = 1.f;
                d->seg_begin.push_back(0);
                // Binding 0 (dynamic): root-relative "Model/Rig/Bone" writes x = 1 + 10*t.
                d->bindings.push_back({hash("Model/Rig/Bone"), anim::kTransformPosition, 4, 0, false, false, 3, 0});
                d->segs.push_back({0.f, 0.f, 0.f, 10.f, 1.f});
                d->seg_begin.push_back(uint32_t(d->segs.size()));
                d->segs.push_back({0.f, 0.f, 0.f, 0.f, 0.f});
                d->seg_begin.push_back(uint32_t(d->segs.size()));
                d->segs.push_back({0.f, 0.f, 0.f, 0.f, 0.f});
                d->seg_begin.push_back(uint32_t(d->segs.size()));
                d->streamed_count = 3;
                d->continuous_streamed_count = 3;
                // Binding 1 (constant): model-relative "Rig/Bone" aliases the SAME slot and writes x = 42.
                // Later binding MUST win over the earlier dynamic binding!
                d->bindings.push_back({hash("Rig/Bone"), anim::kTransformPosition, 4, 0, false, false, 3, 3});
                d->constants = {42.f, 0.f, 0.f};
                clip->data = d;
                clip->length = 1.f;
                clip->loop_time = true;
            }
            RuntimeAnimatorController ctrl(ClassID::AnimatorController);
            ctrl.clips = {clip.get()};
            {
                auto cd = std::make_shared<anim::ControllerData>();
                cd->needs_hold_tracking = false;
                auto& l0 = cd->layers.emplace_back();
                l0.state_machine = 0;
                l0.default_weight = 1.f;
                auto& sm = cd->state_machines.emplace_back();
                auto& st = sm.states.emplace_back();
                st.name_hash = hash("Alias");
                st.full_path_hash = hash("Base.Alias");
                st.blend_tree_index = {0};
                st.blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
                ctrl.data = cd;
            }

            std::vector<GameObject*> roots;
            std::vector<Transform*> bones_out;
            for (int i = 0; i < 3; ++i) {
                auto* root = object("AliasRoot_" + std::to_string(i));
                auto* model = object("Model", root->transform())->transform();
                auto* rig = object("Rig", model)->transform();
                auto* bone_tr = object("Bone", rig)->transform();
                auto* a = new Animator();
                a->set_avatar(&av);
                a->controller = &ctrl;
                a->culling_mode = 0;
                // apply_root_motion=true forces layer() full_override single-clip direct_fcm path;
                // apply_root_motion=false uses PoseSampler::single().
                a->apply_root_motion = use_layer_path;
                root->add_component(a);
                roots.push_back(root);
                bones_out.push_back(bone_tr);
            }
            anim::update(0.f, 0.f, 1.f);
            anim::update(dt, dt, 1.f);
            if (parallel) {
                check(anim::parallel_anim_jobs_for_test() == 3 &&
                          anim::parallel_anim_commits_for_test() == 3,
                      "duplicate-slot alias runs through parallel worker path");
            }
            const float x0 = bones_out[0]->local_position.x;
            for (GameObject* root : roots) player::destroy_immediate(root);
            flush_graveyard();
            return x0;
        };
        for (bool use_layer : {false, true}) {
            const float ser = run_dup_slot_alias(false, use_layer);
            const float par = run_dup_slot_alias(true, use_layer);
            check(std::fabs(ser - 42.f) < 1e-4f && std::fabs(par - 42.f) < 1e-4f,
                  "direct sampling preserves unsplit binding order when distinct paths alias the same slot");
        }
    }
    // CullCompletely parallel gather_frame() + update_mode() hint:
    // 1) Single visibility check per frame when offscreen (cull_completely_hint hits, including with
    //    earlier moving on-screen Animator when offscreen Animators are kQuietTransform).
    // 2) Immediate same-frame invalidation when an earlier Animator moves the target Transform
    //    (both non-quiet and quiet), activates its GameObject, enables its Renderer, swaps its Sprite,
    //    changes its SpriteRenderer size/flip, or widens/moves the Camera.
    {
        const int prev_sw = player::state.screen_width;
        const int prev_sh = player::state.screen_height;
        player::state.screen_width = 1000;
        player::state.screen_height = 1000;

        auto make_const_clip = [](std::vector<anim::Binding> binds, std::vector<float> consts,
                                  std::vector<int32_t> pptr_ids = {}) {
            auto clip = std::make_unique<AnimationClip>();
            auto d = std::make_shared<anim::ClipData>();
            d->loop_time = true;
            d->stop = 1.f;
            d->bindings = std::move(binds);
            d->constants = std::move(consts);
            if (!pptr_ids.empty()) {
                d->pptrs.resize(pptr_ids.size());
                d->pptr_ids = std::move(pptr_ids);
                d->pptr_resolved.assign(d->pptr_ids.size(), 1);
            }
            clip->data = d;
            clip->length = 1.f;
            clip->loop_time = true;
            return clip;
        };
        auto make_simple_ctrl = [](AnimationClip* clip) {
            auto ctrl = std::make_unique<RuntimeAnimatorController>(ClassID::AnimatorController);
            ctrl->clips = {clip};
            auto cd = std::make_shared<anim::ControllerData>();
            cd->needs_hold_tracking = false;
            auto& l0 = cd->layers.emplace_back();
            l0.state_machine = 0;
            l0.default_weight = 1.f;
            auto& sm = cd->state_machines.emplace_back();
            auto& st = sm.states.emplace_back();
            st.name_hash = hash("Run");
            st.full_path_hash = hash("Base.Run");
            st.blend_tree_index = {0};
            st.blend_trees.emplace_back().nodes.emplace_back().clip_index = 0;
            ctrl->data = cd;
            return ctrl;
        };

        auto* sp_small = new render::Sprite();
        sp_small->pixels_per_unit = 100.f;
        sp_small->rect = {0, 0, 100, 100};
        sp_small->pivot_norm = {0.5f, 0.5f};
        sp_small->recompute_bounds();

        auto* sp_big = new render::Sprite();
        sp_big->pixels_per_unit = 100.f;
        sp_big->rect = {0, 0, 2000, 200};  // half-extent 10
        sp_big->pivot_norm = {0.5f, 0.5f};
        sp_big->recompute_bounds();

        auto* sp_pivot = new render::Sprite();
        sp_pivot->pixels_per_unit = 100.f;
        sp_pivot->rect = {0, 0, 400, 100};  // center.x = +2, extents.x = 2
        sp_pivot->pivot_norm = {0.0f, 0.5f};
        sp_pivot->recompute_bounds();

        // Target clip: moves child "Probe" to x = 7.0 when evaluated.
        auto target_clip = make_const_clip(
            {{hash("Probe"), anim::kTransformPosition, 4, 0, false, false, 3, 0}},
            {7.f, 0.f, 0.f});
        auto target_ctrl = make_simple_ctrl(target_clip.get());

        // Part A: 6 offscreen CullCompletely SpriteRenderer Animators hit cull_completely_hint
        // with exactly 1 visibility check per Animator per frame (both stationary and with an
        // earlier moving on-screen Animator when offscreen Animators are kQuietTransform).
        {
            anim::set_parallel_anim_for_test(1);
            auto* cam_go = object("CCCam");
            cam_go->transform()->set_local_position({0.f, 0.f, -10.f});
            auto* cam = new Camera();
            cam->orthographic = true;
            cam->orthographic_size = 5.f;
            cam->aspect = 1.f;
            cam->near_clip = 0.1f;
            cam->far_clip = 100.f;
            cam->culling_mask = 0xffffffffu;
            cam_go->add_component(cam);

            // Earlier on-screen moving Animator (will be enabled in the second sub-check).
            auto mover_clip = std::make_unique<AnimationClip>();
            {
                auto d = std::make_shared<anim::ClipData>();
                d->loop_time = true;
                d->stop = 1.f;
                d->seg_begin.push_back(0);
                d->bindings.push_back({hash("M"), anim::kTransformPosition, 4, 0, false, false, 3, 0});
                d->segs.push_back({0.f, 0.f, 0.f, 5.f, 0.f});
                d->seg_begin.push_back(uint32_t(d->segs.size()));
                d->segs.push_back({0.f, 0.f, 0.f, 0.f, 0.f});
                d->seg_begin.push_back(uint32_t(d->segs.size()));
                d->segs.push_back({0.f, 0.f, 0.f, 0.f, 0.f});
                d->seg_begin.push_back(uint32_t(d->segs.size()));
                d->streamed_count = 3;
                d->continuous_streamed_count = 3;
                mover_clip->data = d;
                mover_clip->length = 1.f;
                mover_clip->loop_time = true;
            }
            auto mover_ctrl = make_simple_ctrl(mover_clip.get());
            auto* mover_go = object("CCMover");
            object("M", mover_go->transform());
            auto* mover_a = new Animator();
            mover_a->controller = mover_ctrl.get();
            mover_a->culling_mode = 0;
            mover_a->enabled = false;
            mover_go->add_component(mover_a);

            std::vector<GameObject*> gos;
            std::vector<Transform*> probes;
            for (int i = 0; i < 6; ++i) {
                auto* go = object("CCOff_" + std::to_string(i));
                go->transform()->set_local_position({50.f + float(i) * 2.f, 0.f, 0.f});
                auto* p = object("Probe", go->transform());
                auto* sr = new render::SpriteRenderer();
                sr->enabled = true;
                sr->sprite = sp_small;
                go->add_component(sr);
                auto* a = new Animator();
                a->controller = target_ctrl.get();
                a->culling_mode = 2;
                go->add_component(a);
                gos.push_back(go);
                probes.push_back(p->transform());
            }

            // Frame 1 binds + populates RendererBoundCache.
            anim::update(dt, dt, 1.f);
            // Frame 2: steady-state parallel gather + update_mode.
            anim::reset_culling_cache_stats();
            anim::update(dt, dt, 1.f);
            const auto st = anim::culling_cache_stats();
            bool all_culled = true;
            for (Transform* p : probes) all_culled &= (p->local_position.x == 0.f);
            check(all_culled && st.cull_completely_hint_hits == 6 && st.bounds_cache_hits == 6 &&
                      st.bounds_recomputes == 0,
                  "CullCompletely parallel hint: single visibility check per offscreen Animator per frame");

            // Mark all 6 offscreen transforms quiet, enable the earlier moving Animator ->
            // moving Animator bumps tgen, yet all 6 quiet offscreen Animators STILL hit cull_completely_hint!
            for (GameObject* go : gos) {
                go->transform()->world_cache_flags_ |= Transform::kTcacheWorldValid;
                go->transform()->mark_quiet_transform();
            }
            player::set_behaviour_enabled(mover_a, true);
            anim::update(dt, dt, 1.f);  // binds mover_a and records quiet_tgen on the 6 offscreen caches
            anim::reset_culling_cache_stats();
            anim::update(dt, dt, 1.f);
            const auto st_q = anim::culling_cache_stats();
            check(st_q.cull_completely_hint_hits == 6 && st_q.bounds_quiet_hits == 6 &&
                      st_q.bounds_recomputes == 0,
                  "CullCompletely parallel hint: quiet offscreen Animators still hit hint despite earlier mover");

            for (GameObject* go : gos) player::destroy_immediate(go);
            player::destroy_immediate(mover_go);
            player::destroy_immediate(cam_go);
            flush_graveyard();
        }

        // Part B: Same-frame invalidation of cull_completely_hint under all earlier-Animator mutation modes.
        enum class MutMode {
            MoveTarget,
            MoveQuietTarget,
            ActivateGO,
            EnableRenderer,
            SwapSprite,
            GrowSize,
            FlipX,
            WidenCamera,
            MoveCamera,
            MoveCameraQuietAfterIntermediate
        };
        auto run_invalidation = [&](bool parallel, MutMode mode) -> bool {
            anim::set_parallel_anim_for_test(parallel ? 1 : 0);
            auto* cam_go = object("CCInvCam");
            cam_go->transform()->set_local_position({0.f, 0.f, -10.f});
            auto* cam = new Camera();
            cam->orthographic = true;
            cam->orthographic_size = 5.f;
            cam->aspect = 1.f;
            cam->near_clip = 0.1f;
            cam->far_clip = 100.f;
            cam->culling_mask = 0xffffffffu;
            cam_go->add_component(cam);

            // Root holding driver Animator (created first -> runs before target Animator) and Target child.
            auto* root = object("CCInvRoot");
            auto* target = object("Target", root->transform());
            auto* probe = object("Probe", target->transform());
            auto* sr = new render::SpriteRenderer();
            sr->enabled = (mode != MutMode::EnableRenderer);
            sr->sprite = (mode == MutMode::SwapSprite) ? nullptr
                       : (mode == MutMode::FlipX) ? sp_pivot
                       : sp_small;
            if (mode == MutMode::GrowSize) {
                sr->draw_mode = 1;
                sr->size = {1.f, 1.f};
            }
            target->add_component(sr);

            // Position Target offscreen (or onscreen if disabled/inactive/null-sprite).
            if (mode == MutMode::ActivateGO || mode == MutMode::EnableRenderer) {
                target->transform()->set_local_position({0.f, 0.f, 0.f});
            } else if (mode == MutMode::FlipX) {
                target->transform()->set_local_position({6.f, 0.f, 0.f});  // unflipped [6,10], flipped [2,6]
            } else if (mode == MutMode::SwapSprite || mode == MutMode::GrowSize || mode == MutMode::WidenCamera) {
                target->transform()->set_local_position({10.f, 0.f, 0.f});
            } else {
                target->transform()->set_local_position({12.f, 0.f, 0.f});
            }

            std::unique_ptr<AnimationClip> driver_clip;
            GameObject* driver_host = root;
            switch (mode) {
                case MutMode::MoveTarget:
                case MutMode::MoveQuietTarget:
                    driver_clip = make_const_clip(
                        {{hash("Target"), anim::kTransformPosition, 4, 0, false, false, 3, 0}},
                        {0.f, 0.f, 0.f});
                    break;
                case MutMode::ActivateGO:
                    driver_clip = make_const_clip(
                        {{hash("Target"), anim::crc32("m_IsActive"), int(ClassID::GameObject), 0, false, false, 1, 0}},
                        {1.f});
                    break;
                case MutMode::EnableRenderer:
                    driver_clip = make_const_clip(
                        {{hash("Target"), anim::crc32("m_Enabled"), int(ClassID::SpriteRenderer), 0, false, false, 1, 0}},
                        {1.f});
                    break;
                case MutMode::SwapSprite:
                    driver_clip = make_const_clip(
                        {{hash("Target"), 0, int(ClassID::SpriteRenderer), anim::kCustomSpriteRenderer, true, false, 1, 0}},
                        {0.f}, {sp_big->instance_id});
                    break;
                case MutMode::GrowSize:
                    driver_clip = make_const_clip(
                        {{hash("Target"), anim::crc32("m_Size.x"), int(ClassID::SpriteRenderer), 0, false, false, 1, 0}},
                        {14.f});
                    break;
                case MutMode::FlipX:
                    driver_clip = make_const_clip(
                        {{hash("Target"), anim::crc32("m_FlipX"), int(ClassID::SpriteRenderer), 0, false, false, 1, 0}},
                        {1.f});
                    break;
                case MutMode::WidenCamera:
                    driver_host = cam_go;
                    driver_clip = make_const_clip(
                        {{0, anim::crc32("orthographic size"), int(ClassID::Camera), 0, false, false, 1, 0}},
                        {15.f});
                    break;
                case MutMode::MoveCamera:
                case MutMode::MoveCameraQuietAfterIntermediate:
                    driver_host = cam_go;
                    driver_clip = make_const_clip(
                        {{0, anim::kTransformPosition, 4, 0, false, false, 3, 0}},
                        {12.f, 0.f, -10.f});
                    break;
            }
            auto driver_ctrl = make_simple_ctrl(driver_clip.get());
            auto* driver_a = new Animator();
            driver_a->controller = driver_ctrl.get();
            driver_a->culling_mode = 0;
            driver_a->enabled = false;  // stays off during prime frame
            driver_host->add_component(driver_a);

            // Optional intermediate offscreen non-quiet Animator created BETWEEN driver_a and target_a:
            // on the camera-move frame, mid_a invalidates its hint, calls animator_visible(), rebuilds
            // s_culling, and re-arms Transform::kAnimatorCameraValid on the camera before target_a runs.
            GameObject* mid_go = nullptr;
            if (mode == MutMode::MoveCameraQuietAfterIntermediate) {
                mid_go = object("CCInvMid");
                mid_go->transform()->set_local_position({80.f, 0.f, 0.f});
                auto* mid_sr = new render::SpriteRenderer();
                mid_sr->enabled = true;
                mid_sr->sprite = sp_small;
                mid_go->add_component(mid_sr);
                auto* mid_a = new Animator();
                mid_a->controller = target_ctrl.get();
                mid_a->culling_mode = 2;
                mid_go->add_component(mid_a);
            }

            // Target CullCompletely Animator (created AFTER driver_a and mid_a so they commit first!).
            auto* target_a = new Animator();
            target_a->controller = target_ctrl.get();
            target_a->culling_mode = 2;
            target->add_component(target_a);

            // Extra dummy offscreen CullCompletely Animator to ensure parallel >= kMinParallelJobs.
            auto* dummy = object("CCInvDummy");
            dummy->transform()->set_local_position({100.f, 0.f, 0.f});
            auto* dummy_sr = new render::SpriteRenderer();
            dummy_sr->sprite = sp_small;
            dummy->add_component(dummy_sr);
            auto* dummy_a = new Animator();
            dummy_a->controller = target_ctrl.get();
            dummy_a->culling_mode = 2;
            dummy->add_component(dummy_a);

            // Prime frame: bind target_a while offscreen (for ActivateGO, bind once while active+offscreen, then deactivate).
            if (mode == MutMode::ActivateGO) {
                target->transform()->set_local_position({12.f, 0.f, 0.f});
                anim::update(dt, dt, 1.f);
                target->transform()->set_local_position({0.f, 0.f, 0.f});
                player::set_active(target, false);
                // Put renderer on a separate child "Vis" toggled by driver_a while target_a stays active!
                player::set_active(target, true);
                auto* vis = object("Vis", target->transform());
                sr->enabled = false;
                auto* vis_sr = new render::SpriteRenderer();
                vis_sr->enabled = true;
                vis_sr->sprite = sp_small;
                vis->add_component(vis_sr);
                player::set_active(vis, false);
                // Rebuild driver_clip to activate "Target/Vis" and rebind target_a to include vis_sr.
                driver_clip = make_const_clip(
                    {{hash("Target/Vis"), anim::crc32("m_IsActive"), int(ClassID::GameObject), 0, false, false, 1, 0}},
                    {1.f});
                driver_ctrl = make_simple_ctrl(driver_clip.get());
                driver_a->controller = driver_ctrl.get();
                anim::rebind(target_a);
                anim::update(dt, dt, 1.f);
            } else {
                anim::update(dt, dt, 1.f);
                if (mode == MutMode::MoveQuietTarget || mode == MutMode::MoveCameraQuietAfterIntermediate) {
                    target->transform()->world_cache_flags_ |= Transform::kTcacheWorldValid;
                    target->transform()->mark_quiet_transform();
                    anim::update(dt, dt, 1.f);
                }
            }
            const bool culled_before = (probe->transform()->local_position.x == 0.f);

            // Enable driver_a and run ONE frame: driver_a makes Target visible BEFORE target_a's turn ->
            // target_a MUST invalidate cull_completely_hint and write Probe.x == 7.0 on this exact frame!
            player::set_behaviour_enabled(driver_a, true);
            anim::update(dt, dt, 1.f);
            const bool animated_same_frame = std::fabs(probe->transform()->local_position.x - 7.f) < 1e-3f;

            if (mid_go) player::destroy_immediate(mid_go);
            player::destroy_immediate(dummy);
            player::destroy_immediate(root);
            player::destroy_immediate(cam_go);
            flush_graveyard();
            return culled_before && animated_same_frame;
        };

        const std::pair<MutMode, const char*> cases[] = {
            {MutMode::MoveTarget, "cull_completely_hint invalidates on same-frame Transform move"},
            {MutMode::MoveQuietTarget, "cull_completely_hint invalidates on same-frame quiet Transform move"},
            {MutMode::ActivateGO, "cull_completely_hint invalidates on same-frame GameObject.SetActive(true)"},
            {MutMode::EnableRenderer, "cull_completely_hint invalidates on same-frame Renderer.enabled=true"},
            {MutMode::SwapSprite, "cull_completely_hint invalidates on same-frame SpriteRenderer.sprite swap"},
            {MutMode::GrowSize, "cull_completely_hint invalidates on same-frame SpriteRenderer.size growth"},
            {MutMode::FlipX, "cull_completely_hint invalidates on same-frame SpriteRenderer.flipX"},
            {MutMode::WidenCamera, "cull_completely_hint invalidates on same-frame Camera.orthographicSize widen"},
            {MutMode::MoveCamera, "cull_completely_hint invalidates on same-frame Camera Transform move"},
            {MutMode::MoveCameraQuietAfterIntermediate,
             "cull_completely_hint invalidates quiet target on same-frame Camera move after intermediate rebuild"},
        };
        for (const auto& [mode, label] : cases) {
            const bool ser = run_invalidation(false, mode);
            const bool par = run_invalidation(true, mode);
            check(ser && par, label);
        }

        retire_object(sp_pivot);
        retire_object(sp_big);
        retire_object(sp_small);
        flush_graveyard();
        player::state.screen_width = prev_sw;
        player::state.screen_height = prev_sh;
    }

    if (argc > 1 && std::strcmp(argv[1], "--bench") == 0) benchmark();
    if (argc > 1 && std::strcmp(argv[1], "--bench-paused") == 0) benchmark_paused();
    anim::set_parallel_anim_for_test(-1);
    check(anim::parallel_anim_enabled() == environment, "restore environment setting");
    FrameWorkers::shutdown();
    return failures ? 1 : 0;
}
