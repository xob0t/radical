// Headless differential test. All actors of a given type share clip data, including
// streamed segments, reference poses and PPtr mappings, but start at different phases.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "animation/animation.h"
#include "animation/animator_internal.h"
#include "animation/humanoid.h"
#include "animation/objects.h"
#include "core/frame_workers.h"
#include "player/player.h"
#include "render/sprite.h"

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

    AnimationClip* make_clip(bool human, int variant, bool event) {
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
            binding({0, anim::kTransformPosition, 4, 0, false, false, 3});
            for (int k = 0; k < 3; ++k) curve(.1f, sign * (k + 1));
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

    RuntimeAnimatorController* controller(bool human, bool multi, bool event = false) {
        auto& c = controllers.emplace_back(std::make_unique<RuntimeAnimatorController>(ClassID::AnimatorController));
        c->clips = {make_clip(human, 0, event), make_clip(human, 1, false)};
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

    Scene(int count, bool event) {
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
            a->controller = human ? humanoid : i % 3 ? layered : single;
            if (human) a->set_avatar(&avatar);
            a->apply_root_motion = i % 3 != 0;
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
            if (event) {
                check(scene.mutated && !scene.group[5].a->enabled, "destruction and disable callback");
                check(anim::get_float(scene.group[4].a, hash("Mix")) == .85f, "updated blend parameter");
            }
        }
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

int main(int argc, char** argv) {
    const bool environment = anim::parallel_anim_enabled();
    if (!FrameWorkers::available()) return 77;
    anim::set_parallel_anim_for_test(1);
    {
        Scene small(3, false);
        anim::update(dt, dt, 1);
        check(anim::parallel_anim_jobs_for_test() == 0, "three actors stay serial");
    }
    {
        Scene mixed(6, false);
        anim::update(0, 0, 1);
        for (int i = 0; i < 3; ++i) mixed.group[i].a->culling_mode = 2;
        anim::update(dt, dt, 1);
        check(anim::parallel_anim_jobs_for_test() == 0, "three eligible out of six stay serial");
    }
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
    if (argc > 1 && std::strcmp(argv[1], "--bench") == 0) benchmark();
    anim::set_parallel_anim_for_test(-1);
    check(anim::parallel_anim_enabled() == environment, "restore environment setting");
    FrameWorkers::shutdown();
    return failures ? 1 : 0;
}
