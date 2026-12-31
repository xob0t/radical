// Contract tests of a PlayableDirector's playback as cutscenes depend on it (player/player.cpp's director_*, and the
// AnimationTrack pose animation/animator_timeline.cpp applies), headless with no managed runtime: the tracks stand for a parsed
// TimelineAsset (tracks_parsed), an ActivationTrack's target and an AnimationTrack's Animator are plain scene objects.
// director_test.cpp covers the graph handle and the time step; this covers what the tracks do to the scene:
// - Play -> Stop -> Play again: a Stop while an activation clip is on runs its post-playback (Revert) and releases
//   the Animator's binding; the second Play starts from initialTime and drives the tracks again;
// - RebuildGraph while playing: the old graph's post-playback runs and its binding is released, time and playback
//   stay, and the next evaluation drives the tracks again;
// - a scene unloading under a playing director: the graph goes, a target in another scene gets its post-playback,
//   an Animator in another scene is released (a target in the unloading scene is skipped: it is going);
// - wrap modes at the end: Hold keeps the last frame (activation on, the pose at the clip's end), None evaluates the
//   end once, shows its pose and stops (post-playback, binding released), Loop starts over (activation and pose from
//   the start);
// - AnimationTrack root curves and root offsets: a clip's root position curve sets the bound Transform's position as
//   recorded (including on an Animator with applyRootMotion), and TransformOffset tracks compose track and clip
//   position/Euler offsets (Z-X-Y order), removeStartOffset, override-track inheritance, and unkeyed root channels;
// - release leaves the last pose in place until another animation or script writes that property.
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "animation/animation.h"
#include "animation/data.h"
#include "animation/objects.h"
#include "animation/timeline.h"
#include "core/object.h"
#include "player/active.h"
#include "player/player.h"
#include "render/sprite.h"
#include "test_runner.h"

namespace {

using namespace radical;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

bool near(double a, double b, double eps = 1e-3) { return std::fabs(a - b) <= eps; }

GameObject* make_go(const char* name, bool active = true, int32_t scene = 0) {
    auto* go = new GameObject();
    go->name = name;
    go->add_component(new Transform());
    go->set_active_self(active);
    go->scene_handle = scene;
    return go;
}

// One streamed curve's keys (time, value), linear between them (animator_test.cpp's helper).
void add_curve(anim::ClipData& d, const std::vector<std::pair<float, float>>& keys) {
    const uint32_t curve = uint32_t(d.seg_begin.empty() ? 0 : d.seg_begin.size() - 1);
    if (d.seg_begin.empty()) d.seg_begin.push_back(0);
    d.segs.push_back({-FLT_MAX, 0, 0, 0, keys.front().second});
    for (size_t i = 0; i < keys.size(); i++) {
        float slope = 0;
        if (i + 1 < keys.size())
            slope = (keys[i + 1].second - keys[i].second) / (keys[i + 1].first - keys[i].first);
        d.segs.push_back({keys[i].first, 0, 0, slope, keys[i].second});
    }
    d.seg_begin.push_back(uint32_t(d.segs.size()));
    d.streamed_count = curve + 1;
}

// A 2 s clip whose root position curve walks x from 0 to 2 (y and z stay 0), as a recorded path is.
AnimationClip* walk_clip() {
    auto d = std::make_shared<anim::ClipData>();
    anim::Binding b;
    b.path = 0;
    b.attribute = anim::kTransformPosition;
    b.type_id = 4;
    b.curves = 3;
    b.first_curve = 0;
    d->bindings.push_back(b);
    add_curve(*d, {{0.0f, 0.0f}, {2.0f, 2.0f}});
    add_curve(*d, {{0.0f, 0.0f}});
    add_curve(*d, {{0.0f, 0.0f}});
    d->has_root_curve = true;
    d->root_binding = 0;
    d->start = 0;
    d->stop = 2.0f;
    auto* c = new AnimationClip();
    c->name = "Walk";
    c->length = 2.0f;
    c->data = std::move(d);
    return c;
}

// An Animator without a controller (as Timeline binds one) on a GameObject resting at x = 5.
Animator* actor(const char* name, int32_t scene = 0, bool root_motion = false) {
    GameObject* go = make_go(name, true, scene);
    go->transform()->set_local_position({5, 0, 0});
    auto* a = new Animator();
    go->add_component(a);
    a->apply_root_motion = root_motion;
    a->ensure_initialized();
    return a;
}

float x_of(Animator* a) { return a->game_object->transform()->local_position.x; }

// The director let go of the Animator (no pose of its own any more).
bool released(Animator* a) { return !a->timeline; }

// A controller whose sole state has no curves for the track target.
RuntimeAnimatorController* idle_controller() {
    auto d = std::make_shared<anim::ClipData>();
    d->start = 0;
    d->stop = 1.0f;
    auto* idle = new AnimationClip();
    idle->name = "Idle";
    idle->length = 1.0f;
    idle->data = std::move(d);
    anim::State s;
    s.name_hash = anim::crc32(std::string("Idle"));
    s.full_path_hash = anim::crc32(std::string("Base Layer.Idle"));
    s.blend_tree_index = {0};
    anim::BlendTree t;
    anim::BlendNode leaf;
    leaf.clip_index = 0;
    t.nodes.push_back(leaf);
    s.blend_trees.push_back(t);
    anim::StateMachine sm;
    sm.states = {s};
    auto* c = new RuntimeAnimatorController(ClassID::AnimatorController);
    c->clips = {idle};
    auto cd = std::make_shared<anim::ControllerData>();
    cd->state_machines = {sm};
    cd->layers = {anim::Layer{}};
    c->data = std::move(cd);
    return c;
}

// A director whose clips end at `duration` (a BasedOnClips TimelineAsset, so it ends one tick before them, as Unity's
// does: timeline_asset_duration): an ActivationTrack clip over [on_from, on_to) on `target` with its post-playback
// state (0 Active, 1 Inactive, 2 Revert, 3 LeaveAsIs), and an AnimationTrack playing `clip` over [0, duration) on
// `animator` (either may be null).
PlayableDirector* director(double duration, GameObject* owner, GameObject* target, int32_t post, double on_from,
                           double on_to, Animator* animator, AnimationClip* clip) {
    auto* pd = new PlayableDirector();
    if (owner) owner->add_component(pd);
    pd->tracks_parsed = true;
    pd->duration = player::timeline_asset_duration(0, 0.0, duration);
    pd->wrap_mode = 0;
    pd->update_mode = 3;  // Manual: only the test moves it
    if (target) {
        PlayableDirector::ActivationTrackState t;
        t.target_id = target->instance_id;
        t.post_playback_state = post;
        t.clips.push_back({on_from, on_to});
        pd->activation_tracks.push_back(t);
    }
    if (animator && clip) {
        PlayableDirector::AnimationTrackState tr;
        tr.animator_id = animator->instance_id;
        PlayableDirector::AnimationClipState c;
        c.start = 0.0;
        c.end = duration;
        c.clip_id = clip->instance_id;
        tr.layers.push_back({c});
        pd->animation_tracks.push_back(tr);
    }
    return pd;
}

// The animation update, where a director's pose reaches its Animators.
void animate() { anim::update(0.0f, 0.0f, 1.0f); }

}  // namespace

RADICAL_TEST_MAIN() {
    AnimationClip* walk = walk_clip();

    // 1. Play -> Stop -> Play again.
    {
        GameObject* owner = make_go("cutscene");
        GameObject* prop = make_go("prop", false);
        Animator* a = actor("actor");
        PlayableDirector* pd = director(2.0, owner, prop, 2 /* Revert */, 0.0, 1.0, a, walk);
        pd->initial_time = 0.5;
        player::director_play(pd);
        animate();
        expect(prop->active_self() && near(x_of(a), 0.5), "Play: from initialTime, activation on and the pose at 0.5");
        player::director_advance(pd, 0.25);
        animate();
        expect(near(pd->time, 0.75) && prop->active_self() && near(x_of(a), 0.75) && !released(a),
               "advance: the clip still on, the pose at 0.75");
        player::director_stop(pd);
        animate();
        expect(pd->play_state == 0 && near(pd->time, 0.0), "Stop: stopped at time 0");
        expect(prop->active_self(), "Stop while the clip is on: post-playback is deferred until flush_director_post_playback");
        player::flush_director_post_playback();
        expect(!prop->active_self(), "Stop while the clip is on: Revert puts the target back as it was before Play (inactive)");
        expect(released(a), "Stop: the graph releases its Animator binding");
        expect(near(x_of(a), 0.75), "Stop: an Animator without a controller keeps the last pose (no revert)");
        player::director_play(pd);
        animate();
        expect(pd->play_state == 1 && near(pd->time, 0.5) && prop->active_self() && near(x_of(a), 0.5),
               "Play again: from initialTime, activation on again, the pose again");
        expect(player::director_of_graph(player::director_graph(pd)) == pd, "Play again: a valid graph");
        player::director_stop(pd);
    }

    // 2. RebuildGraph while playing.
    {
        GameObject* owner = make_go("cutscene");
        GameObject* prop = make_go("prop", false);
        Animator* a = actor("actor");
        PlayableDirector* pd = director(2.0, owner, prop, 1 /* Inactive */, 0.0, 2.0, a, walk);
        player::director_play(pd);
        player::director_advance(pd, 0.75);
        animate();
        const bool before = prop->active_self() && near(x_of(a), 0.75);
        player::director_rebuild_graph(pd);
        animate();
        expect(before && !prop->active_self() && released(a),
               "RebuildGraph: the old graph's post-playback runs (Inactive) and its Animator binding is released");
        expect(near(x_of(a), 0.75), "RebuildGraph: the released Animator keeps the last pose");
        expect(pd->play_state == 1 && near(pd->time, 0.75), "RebuildGraph: time and playback stay");
        // The rebuilt graph re-reads the asset; here the same tracks stand for it.
        pd->tracks_parsed = true;
        player::director_advance(pd, 0.25);
        animate();
        expect(prop->active_self() && near(x_of(a), 1.0) && !released(a),
               "after RebuildGraph the next evaluation drives the tracks again");
        player::director_stop(pd);
    }

    // 3. A scene unloading under a playing director.
    {
        const int32_t keep = player::add_empty_scene_for_test("Keep");
        const int32_t gone = player::add_empty_scene_for_test("Gone");
        GameObject* owner = make_go("cutscene", true, gone);
        GameObject* inside = make_go("inside", false, gone);
        GameObject* outside = make_go("outside", false, keep);
        Animator* a = actor("actor", keep);
        PlayableDirector* pd = director(2.0, owner, outside, 1 /* Inactive */, 0.0, 2.0, a, walk);
        PlayableDirector::ActivationTrackState in_track;
        in_track.target_id = inside->instance_id;
        in_track.post_playback_state = 0;  // Active: skipped, its object is being destroyed with the scene
        in_track.clips.push_back({0.0, 2.0});
        pd->activation_tracks.push_back(in_track);
        player::director_play(pd);
        player::director_advance(pd, 0.5);
        animate();
        const bool playing = outside->active_self() && inside->active_self() && near(x_of(a), 0.5);
        const int32_t pd_id = pd->instance_id;
        const player::PlayableGraphHandle g = player::director_graph(pd);
        expect(player::unload_scene_runtime(gone), "the director's scene unloads");
        player::flush_director_post_playback();
        animate();
        expect(playing && !find_object(pd_id) && !player::director_of_graph(g), "the director and its graph are gone");
        expect(!outside->active_self(), "a target in another scene gets its post-playback (Inactive)");
        expect(released(a), "an Animator in another scene is released");
        expect(near(x_of(a), 0.5), "the released Animator in another scene keeps the last pose");
        player::unload_scene_runtime(keep);
    }

    // 4. Wrap modes at the end: what the tracks show.
    for (int32_t wrap : {0, 2, 1}) {
        GameObject* owner = make_go("cutscene");
        GameObject* last = make_go("last", false);
        Animator* a = actor("actor");
        // The activation clip runs to the end; the director is 2 s long.
        PlayableDirector* pd = director(2.0, owner, last, 1 /* Inactive */, 1.5, 2.0, a, walk);
        pd->wrap_mode = wrap;
        player::director_play(pd);
        player::director_advance(pd, 1.75);
        animate();
        const bool mid = last->active_self() && near(x_of(a), 1.75);
        if (wrap == 0) {
            player::director_advance(pd, 1.0);
            animate();
            expect(mid && pd->play_state == 1 && near(pd->time, 2.0) && last->active_self() && near(x_of(a), 2.0),
                   "Hold: past the end it keeps the last frame: the clip running to the end still on, the pose at the "
                   "clip's end");
        } else if (wrap == 2) {
            player::director_advance(pd, 1.0);
            animate();
            expect(mid && pd->play_state == 0 && last->active_self() && released(a),
                   "None: past the end it stops: target stays active until PostLateUpdate post-playback flush, Animator released");
            player::flush_director_post_playback();
            expect(!last->active_self(), "None: post-playback flush applies Inactive");
            expect(near(x_of(a), 2.0), "None: the end's pose is shown before the stop and stays (whatever the step)");
        } else {
            player::director_advance(pd, 0.5);  // 2.25 -> 0.25
            animate();
            expect(mid && pd->play_state == 1 && near(pd->time, 0.25) && !last->active_self() && near(x_of(a), 0.25),
                   "Loop: past the end it starts over: activation and pose from the start");
        }
        player::director_stop(pd);
    }

    // 5. AnimationTrack root curves and root offsets (track/clip position & Euler, removeStartOffset, override track).
    {
        GameObject* owner = make_go("cutscene");
        Animator* plain = actor("plain");
        Animator* motion = actor("root-motion", 0, true);
        PlayableDirector* pd = director(2.0, owner, nullptr, 0, 0, 0, plain, walk);
        PlayableDirector::AnimationTrackState tr = pd->animation_tracks[0];
        tr.animator_id = motion->instance_id;
        pd->animation_tracks.push_back(tr);
        player::director_play(pd);
        player::director_advance(pd, 1.5);
        animate();
        expect(near(x_of(plain), 1.5), "a root position curve sets the bound Transform's position as recorded");
        expect(near(x_of(motion), 1.5), "applyRootMotion doesn't turn it into motion under a director");
        animate();
        expect(near(x_of(motion), 1.5), "the pose holds while the director gives no new one");
        player::director_stop(pd);
        animate();
        expect(released(plain) && released(motion), "Stop releases both bindings");

        auto quat_near = [](const Quaternion& a, const Quaternion& b) {
            return std::fabs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w) > 0.9999f;
        };
        auto pos_near = [](const Vector3& a, float x, float y, float z) {
            return near(a.x, x) && near(a.y, y) && near(a.z, z);
        };
        auto apply_offset = [](PlayableDirector::AnimationClipState& c, const anim::TrackOffsetSource& src,
                               const Vector3& clip_pos, const Vector3& clip_euler, bool remove_start = false) {
            c.root_offset = anim::timeline_root_offset(src, clip_pos, clip_euler, c.offset_pos, c.offset_rot);
            c.remove_start = remove_start;
        };

        // 5a. Track offset moves the recorded path by m_Position.
        {
            GameObject* o = make_go("cutscene-offset");
            Animator* a = actor("actor-offset");
            PlayableDirector* d = director(2.0, o, nullptr, 0, 0, 0, a, walk);
            anim::TrackOffsetSource src;
            src.position = {0.0f, -7.11f, -8.0f};
            apply_offset(d->animation_tracks[0].layers[0][0], src, {0, 0, 0}, {0, 0, 0});
            player::director_play(d);
            player::director_advance(d, 1.0);
            animate();
            expect(pos_near(a->game_object->transform()->local_position, 1.0f, -7.11f, -8.0f),
                   "track offset m_Position (0, -7.11, -8) moves the recorded path");
            player::director_stop(d);
        }

        // 5b. Track Euler rotation (Z-X-Y order) composed over the clip's Euler rotation turns the path.
        {
            GameObject* o = make_go("cutscene-rot");
            Animator* a = actor("actor-rot");
            PlayableDirector* d = director(2.0, o, nullptr, 0, 0, 0, a, walk);
            anim::TrackOffsetSource src;
            src.euler = {90.0f, 0.0f, 90.0f};  // Z 90 then X 90: (1,0,0) -> (0,1,0) -> (0,0,1)
            apply_offset(d->animation_tracks[0].layers[0][0], src, {0, 0, 0}, {0.0f, 90.0f, 0.0f});
            player::director_play(d);
            player::director_advance(d, 1.0);  // walk(1) = (1,0,0) -> clip Y 90: (0,0,-1) -> track Z 90, X 90: (0,1,0)
            animate();
            expect(pos_near(a->game_object->transform()->local_position, 0.0f, 1.0f, 0.0f),
                   "track Euler (Z-X-Y) composed over clip Euler turns the recorded path");
            player::director_stop(d);
        }

        // 5c. removeStartOffset plays relative to first frame under 90-degree track rotation, and a position-only clip
        // turns the rest rotation.
        {
            auto path_data = std::make_shared<anim::ClipData>();
            anim::Binding b;
            b.path = 0;
            b.attribute = anim::kTransformPosition;
            b.type_id = 4;
            b.curves = 3;
            b.first_curve = 0;
            path_data->bindings.push_back(b);
            add_curve(*path_data, {{0.0f, 1.0f}, {1.0f, 1.0f}});
            add_curve(*path_data, {{0.0f, 7.0f}, {1.0f, 12.0f}});
            add_curve(*path_data, {{0.0f, 0.0f}});
            path_data->has_root_curve = true;
            path_data->root_binding = 0;
            path_data->start = 0.0f;
            path_data->stop = 1.0f;
            auto* path_clip = new AnimationClip();
            path_clip->name = "PathOffset";
            path_clip->length = 1.0f;
            path_clip->data = std::move(path_data);

            GameObject* o = make_go("cutscene-rso");
            Animator* a = actor("actor-rso");
            a->game_object->transform()->local_rotation = anim::euler_degrees({0.0f, 0.0f, 30.0f});
            PlayableDirector* d = director(1.0, o, nullptr, 0, 0, 0, a, path_clip);
            anim::TrackOffsetSource src;
            src.position = {0.0f, -5.0f, 0.0f};
            src.euler = {0.0f, 0.0f, 90.0f};
            apply_offset(d->animation_tracks[0].layers[0][0], src, {0, 0, 0}, {0, 0, 0}, true);
            player::director_play(d);
            player::director_advance(d, 1.0);
            animate();
            // Relative to first frame (1, 7, 0): (0, 5, 0), rotated 90 deg about Z: (-5, 0, 0), plus (0, -5, 0).
            expect(pos_near(a->game_object->transform()->local_position, -5.0f, -5.0f, 0.0f),
                   "removeStartOffset plays the path relative to its first frame under a 90-degree track rotation");
            expect(quat_near(a->game_object->transform()->local_rotation, anim::euler_degrees({0.0f, 0.0f, 120.0f})),
                   "a position-only clip turns the root's rest rotation by the track offset");
            player::director_stop(d);
        }

        // 5d. An override clip composes its parent's offset over its own clip offset (the inheritance itself happens in
        // player.cpp's parse_animation_track, which this case doesn't run).
        {
            GameObject* o = make_go("cutscene-override");
            Animator* a = actor("actor-override");
            PlayableDirector* d = director(2.0, o, nullptr, 0, 0, 0, a, walk);
            anim::TrackOffsetSource parent;
            parent.position = {10.0f, 0.0f, 0.0f};
            parent.euler = {0.0f, 0.0f, 90.0f};
            apply_offset(d->animation_tracks[0].layers[0][0], parent, {0, 0, 0}, {0, 0, 0});
            PlayableDirector::AnimationClipState ov = d->animation_tracks[0].layers[0][0];
            apply_offset(ov, parent, {2.0f, 0.0f, 0.0f}, {0, 0, 0});
            d->animation_tracks[0].layers.push_back({ov});
            player::director_play(d);
            player::director_advance(d, 1.0);
            animate();
            // Override clip: walk(1) = (1,0,0) + clip offset (2,0,0) = (3,0,0), rotated 90 deg Z = (0,3,0), + (10,0,0).
            expect(pos_near(a->game_object->transform()->local_position, 10.0f, 3.0f, 0.0f),
                   "an override clip composes its parent's offset over its own clip offset");
            player::director_stop(d);
        }

        // 5e. A rotation-only clip still gets the track's translation from the root's rest position.
        {
            auto spin_data = std::make_shared<anim::ClipData>();
            anim::Binding b;
            b.path = 0;
            b.attribute = anim::kTransformEuler;
            b.type_id = 4;
            b.curves = 3;
            b.first_curve = 0;
            spin_data->bindings.push_back(b);
            add_curve(*spin_data, {{0.0f, 0.0f}});
            add_curve(*spin_data, {{0.0f, 0.0f}});
            add_curve(*spin_data, {{0.0f, 45.0f}});
            spin_data->start = 0.0f;
            spin_data->stop = 1.0f;
            auto* spin_clip = new AnimationClip();
            spin_clip->name = "SpinOnly";
            spin_clip->length = 1.0f;
            spin_clip->data = std::move(spin_data);

            GameObject* o = make_go("cutscene-spin");
            Animator* a = actor("actor-spin");
            a->game_object->transform()->set_local_position({2.0f, 3.0f, 0.0f});
            PlayableDirector* d = director(1.0, o, nullptr, 0, 0, 0, a, spin_clip);
            anim::TrackOffsetSource up;
            up.position = {0.0f, 10.0f, 0.0f};
            apply_offset(d->animation_tracks[0].layers[0][0], up, {0, 0, 0}, {0, 0, 0});
            player::director_play(d);
            player::director_advance(d, 0.5);
            animate();
            expect(pos_near(a->game_object->transform()->local_position, 2.0f, 13.0f, 0.0f),
                   "a rotation-only clip still gets the track translation from the root's rest position");
            expect(quat_near(a->game_object->transform()->local_rotation, anim::euler_degrees({0.0f, 0.0f, 45.0f})),
                   "and applies its root rotation curve");
            player::director_stop(d);
        }
    }

    // 6. A controller that does not bind the property leaves the last pose alone.
    {
        GameObject* owner = make_go("cutscene");
        Animator* a = actor("controlled");
        a->controller = idle_controller();
        a->runtime.reset();
        a->ensure_initialized();
        PlayableDirector* pd = director(2.0, owner, nullptr, 0, 0, 0, a, walk);
        player::director_play(pd);
        player::director_advance(pd, 1.0);
        animate();
        const bool posed = near(x_of(a), 1.0);
        player::director_stop(pd);
        expect(posed && released(a) && near(x_of(a), 1.0),
               "controller: right after Stop the last pose stays (a stopped handler or OnDisable reads it)");
        animate();
        expect(near(x_of(a), 1.0), "controller: the next update retains the track-only position");
        animate();
        expect(near(x_of(a), 1.0), "controller: and keeps it");
    }

    // Repeating the controller's previous pose still requires a write after the track moved it.
    {
        Animator* a = actor("resume");
        a->controller = idle_controller();
        a->controller->clips[0] = walk;
        a->runtime.reset();
        a->ensure_initialized();
        a->speed = 0.0f;
        animate();
        const bool initial = near(x_of(a), 0.0);
        PlayableDirector* pd = director(2.0, make_go("takeover"), nullptr, 0, 0, 0, a, walk);
        player::director_play(pd);
        player::director_advance(pd, 1.0);
        animate();
        const bool posed = near(x_of(a), 1.0);
        player::director_stop(pd);
        animate();
        expect(initial && posed && near(x_of(a), 0.0), "controller: a bound curve takes back the track target");
    }

    // 7. Timeline AnimationTracks apply before AnimatorControllers in anim::update(), and controllers
    //    newly activated during apply_timelines() defer evaluation until the next frame (matching Unity).
    {
        auto step_active_clip = [](const char* name, const char* path,
                                   const std::vector<std::pair<float, float>>& keys, float len) {
            auto d = std::make_shared<anim::ClipData>();
            anim::Binding b;
            b.path = anim::crc32(std::string(path));
            b.attribute = anim::crc32(std::string("m_IsActive"));
            b.type_id = 1;  // GameObject
            b.curves = 1;
            b.first_curve = 0;
            d->bindings.push_back(b);
            d->seg_begin.push_back(0);
            d->segs.push_back({-FLT_MAX, 0, 0, 0, keys.front().second});
            for (const auto& kv : keys) d->segs.push_back({kv.first, 0, 0, 0, kv.second});
            d->seg_begin.push_back(uint32_t(d->segs.size()));
            d->streamed_count = 1;
            d->start = 0.0f;
            d->stop = len;
            auto* c = new AnimationClip();
            c->name = name;
            c->length = len;
            c->data = std::move(d);
            return c;
        };
        auto ctrl_with_clip = [](AnimationClip* clip) {
            RuntimeAnimatorController* c = idle_controller();
            c->clips[0] = clip;
            return c;
        };

        AnimationClip* emitter_on = step_active_clip("EmitterOn", "Emitter", {{0.0f, 1.0f}}, 1.0f);
        RuntimeAnimatorController* sub_ctrl = ctrl_with_clip(emitter_on);
        AnimationClip* hide_then_show =
            step_active_clip("HideThenShow", "Child", {{0.0f, 0.0f}, {0.5f, 1.0f}}, 1.0f);

        // 7a. Early-created and late-created child controllers under a Timeline-hidden child.
        GameObject* owner = make_go("cutscene-sub-ctrl");
        GameObject* early_sub = make_go("SubEarly", true);
        auto* early_anim = new Animator();
        early_anim->controller = sub_ctrl;
        early_sub->add_component(early_anim);
        early_anim->ensure_initialized();
        GameObject* early_emitter = make_go("Emitter", false);
        early_emitter->transform()->set_parent(early_sub->transform(), false);

        GameObject* parent = make_go("Parent", true);
        auto* parent_anim = new Animator();
        parent->add_component(parent_anim);
        parent_anim->ensure_initialized();
        GameObject* child = make_go("Child", true);
        child->transform()->set_parent(parent->transform(), false);
        early_sub->transform()->set_parent(child->transform(), false);

        GameObject* late_sub = make_go("SubLate", true);
        late_sub->transform()->set_parent(child->transform(), false);
        auto* late_anim = new Animator();
        late_anim->controller = sub_ctrl;
        late_sub->add_component(late_anim);
        late_anim->ensure_initialized();
        GameObject* late_emitter = make_go("Emitter", false);
        late_emitter->transform()->set_parent(late_sub->transform(), false);

        player::set_active(parent, false);

        PlayableDirector* pd = director(1.0, owner, parent, 2 /* Revert */, 0.25, 1.0, parent_anim, hide_then_show);
        player::director_play(pd);
        anim::update(0.02f, 0.02f, 1.0f);
        expect(!parent->active_self() && child->active_self() && !early_emitter->active_self() &&
                   !late_emitter->active_self(),
               "sub-ctrl: before activation clip, parent stays inactive and AnimationTrack leaves child untouched");

        player::director_advance(pd, 0.30);
        anim::update(0.02f, 0.02f, 1.0f);
        expect(parent->active_self() && !child->active_self() && !early_emitter->active_self() &&
                   !late_emitter->active_self(),
               "sub-ctrl: on activation frame, Timeline hides Child before early/late child controllers run");

        player::director_advance(pd, 0.30);  // t = 0.60: AnimationTrack turns Child ON
        anim::update(0.02f, 0.02f, 1.0f);
        expect(child->active_self() && !early_emitter->active_self() && !late_emitter->active_self(),
               "sub-ctrl: controllers activated during apply_timelines() defer evaluation to the next frame");

        anim::update(0.02f, 0.02f, 1.0f);
        expect(early_emitter->active_self() && late_emitter->active_self(),
               "sub-ctrl: deferred child controllers evaluate on the next anim::update()");
        player::director_stop(pd);

        // 7b. Control: ActivationTrack alone (no AnimationTrack hiding the child) runs the controller same frame.
        GameObject* ctrl_owner = make_go("cutscene-act-only");
        GameObject* ctrl_parent = make_go("ActOnlyParent", true);
        GameObject* ctrl_sub = make_go("Sub", true);
        ctrl_sub->transform()->set_parent(ctrl_parent->transform(), false);
        auto* ctrl_sub_anim = new Animator();
        ctrl_sub_anim->controller = sub_ctrl;
        ctrl_sub->add_component(ctrl_sub_anim);
        ctrl_sub_anim->ensure_initialized();
        GameObject* ctrl_emitter = make_go("Emitter", false);
        ctrl_emitter->transform()->set_parent(ctrl_sub->transform(), false);
        player::set_active(ctrl_parent, false);

        PlayableDirector* pd2 = director(1.0, ctrl_owner, ctrl_parent, 2, 0.25, 1.0, nullptr, nullptr);
        player::director_play(pd2);
        player::director_advance(pd2, 0.30);
        anim::update(0.02f, 0.02f, 1.0f);
        expect(ctrl_parent->active_self() && ctrl_emitter->active_self(),
               "act-only-ctrl: ActivationTrack without hiding AnimationTrack evaluates child controller same frame");
        player::director_stop(pd2);

        // 7c. Regression: a previously running Animator reactivated and then deactivated again during the same
        //     apply_timelines() pass must still run note_inactive() in update_mode(0) (and write_defaults_on_disable)
        //     rather than skipping cleanup because deferred_controller_pass was stamped on activation.
        GameObject* bounce_root1 = make_go("BounceRoot1", true);
        auto* bounce_anim1 = new Animator();
        bounce_root1->add_component(bounce_anim1);
        bounce_anim1->ensure_initialized();
        GameObject* bounce_sub = make_go("Sub", true);
        bounce_sub->transform()->set_parent(bounce_root1->transform(), false);
        auto* bounce_sub_anim = new Animator();
        bounce_sub_anim->controller = sub_ctrl;
        bounce_sub_anim->write_defaults_on_disable = true;
        bounce_sub->add_component(bounce_sub_anim);
        bounce_sub_anim->ensure_initialized();
        GameObject* bounce_emitter = make_go("Emitter", false);
        bounce_emitter->transform()->set_parent(bounce_sub->transform(), false);

        // Run once so bounce_sub_anim creates its runtime and turns Emitter ON (default value was OFF).
        anim::update(0.02f, 0.02f, 1.0f);
        expect(bounce_emitter->active_self() && bounce_sub_anim->runtime != nullptr,
               "bounce-disable: initial update creates runtime and drives Emitter ON");

        // Disable bounce_sub before anim::update (so runtime is still alive), then have an earlier-creation
        // Timeline re-enable bounce_sub (stamping deferred_controller_pass) and a later-creation Timeline
        // disable bounce_root1 in the same apply_timelines() pass.
        player::set_active(bounce_sub, false);
        AnimationClip* enable_sub = step_active_clip("EnableSub", "Sub", {{0.0f, 1.0f}}, 1.0f);
        GameObject* bounce_wrap = make_go("BounceWrap", true);
        bounce_root1->transform()->set_parent(bounce_wrap->transform(), false);
        auto* wrap_anim = new Animator();
        bounce_wrap->add_component(wrap_anim);
        wrap_anim->ensure_initialized();
        AnimationClip* disable_child_root1 =
            step_active_clip("DisableChildRoot1", "BounceRoot1", {{0.0f, 0.0f}}, 1.0f);

        PlayableDirector* pd_on = director(1.0, make_go("pd-on"), nullptr, 0, 0, 0, bounce_anim1, enable_sub);
        PlayableDirector* pd_off =
            director(1.0, make_go("pd-off"), nullptr, 0, 0, 0, wrap_anim, disable_child_root1);
        player::director_play(pd_on);
        player::director_play(pd_off);
        player::director_advance(pd_on, 0.1);
        player::director_advance(pd_off, 0.1);
        anim::update(0.02f, 0.02f, 1.0f);
        expect(!bounce_sub->active_in_hierarchy() && bounce_sub_anim->runtime == nullptr &&
                   !bounce_emitter->active_self(),
               "bounce-disable: note_inactive() still clears runtime and writes defaults when disabled after mid-pass activation");
        player::director_stop(pd_on);
        player::director_stop(pd_off);
        player::flush_director_post_playback();
    }

    // 8. PlayableDirector.time at/past clipEnd (1 DiscreteTime tick past duration) and negative times, with and
    //    without Evaluate() (tests/conformance timeline-end-eval-*).
    {
        // 8a. None with ActivationTrack (LeaveAsIs + Revert) ending flush at clipEnd = 2.0:
        //     set_time(2.0) + Evaluate() leaves time unclamped (2.0), sets eval_done (state reports Paused) without
        //     activating the clip yet; the following director_advance() clamps to duration (1.999999999999),
        //     activates both targets, stops the director, and defers Revert until flush_director_post_playback().
        GameObject* owner = make_go("cutscene-skip");
        GameObject* leave = make_go("leave", false);
        GameObject* revert = make_go("revert", false);
        Animator* a = actor("skip-actor");
        PlayableDirector* pd = director(2.0, owner, leave, 3 /* LeaveAsIs */, 1.5, 2.0, a, walk);
        pd->wrap_mode = 2;  // None
        PlayableDirector::ActivationTrackState rev_tr;
        rev_tr.target_id = revert->instance_id;
        rev_tr.post_playback_state = 2;  // Revert
        rev_tr.clips.push_back({1.5, 2.0});
        pd->activation_tracks.push_back(rev_tr);
        player::director_play(pd);
        player::director_advance(pd, 0.02);
        animate();
        expect(!leave->active_self() && !revert->active_self(), "end-eval None: targets inactive before clip start");

        player::director_set_time(pd, 2.0);
        expect(pd->time == 2.0 && !pd->eval_done && !leave->active_self(),
               "end-eval None: set_time(clipEnd) stores unclamped clipEnd without evaluating");
        player::director_evaluate(pd);
        expect(pd->time == 2.0 && pd->play_state == 1 && pd->eval_done && !leave->active_self() && !revert->active_self() &&
                   near(x_of(a), 2.0),
               "end-eval None: Evaluate() at clipEnd leaves time=clipEnd, marks eval_done, animates to end, does not activate [1.5, 2.0)");
        player::director_advance(pd, 0.02);
        animate();
        expect(pd->play_state == 0 && !pd->eval_done && near(pd->time, 0.0) && leave->active_self() && revert->active_self(),
               "end-eval None: next DirectorUpdate clamps to duration, activates clip-to-end targets, and stops");
        player::flush_director_post_playback();
        expect(leave->active_self() && !revert->active_self(),
               "end-eval None: post-playback flush keeps LeaveAsIs active and reverts Revert");

        // 8b. Far past duration (duration + 5.0) + Evaluate() on None, Hold, Loop.
        for (int32_t wrap : {2, 0, 1}) {
            GameObject* o = make_go("far");
            GameObject* t = make_go("far-target", false);
            PlayableDirector* d = director(2.0, o, t, 3 /* LeaveAsIs */, 1.5, 2.0, nullptr, nullptr);
            d->wrap_mode = wrap;
            player::director_play(d);
            const double far_t = d->duration + 5.0;
            player::director_set_time(d, far_t);
            player::director_evaluate(d);
            const bool eval_ok = (d->time == far_t) && !t->active_self() && (d->eval_done == (wrap == 2));
            player::director_advance(d, 0.02);
            if (wrap == 2) {
                expect(eval_ok && d->play_state == 0 && t->active_self(),
                       "far-past None: Evaluate() marks eval_done, next advance clamps to duration, activates, and stops");
            } else if (wrap == 0) {
                expect(eval_ok && d->play_state == 1 && d->time == d->duration && t->active_self(),
                       "far-past Hold: next advance clamps to duration and activates clip-to-end target");
            } else {
                // dur ~= 2.0, far_t = dur + 5.0 ~= 7.0, +0.02 -> fmod(7.02, 2.0) ~= 1.02.
                expect(eval_ok && d->play_state == 1 && near(d->time, 1.02) && !t->active_self(),
                       "far-past Loop: next advance wraps modulo duration");
            }
            player::director_stop(d);
            player::flush_director_post_playback();
        }

        // 8c. set_time(clipEnd) WITHOUT Evaluate(): next advance consumes time_dirty with dt = 0 (unclamped).
        {
            GameObject* o_none = make_go("no-eval-none");
            GameObject* t_none = make_go("no-eval-none-target", false);
            PlayableDirector* d_none = director(2.0, o_none, t_none, 3, 1.5, 2.0, nullptr, nullptr);
            d_none->wrap_mode = 2;
            player::director_play(d_none);
            player::director_set_time(d_none, 2.0);
            player::director_advance(d_none, 0.02);
            expect(d_none->play_state == 0 && !t_none->active_self(),
                   "no-eval None: first advance evaluates at unclamped clipEnd (dt=0, target stays off) and stops");

            GameObject* o_hold = make_go("no-eval-hold");
            GameObject* t_hold = make_go("no-eval-hold-target", false);
            PlayableDirector* d_hold = director(2.0, o_hold, t_hold, 3, 1.5, 2.0, nullptr, nullptr);
            d_hold->wrap_mode = 0;
            player::director_play(d_hold);
            player::director_set_time(d_hold, 2.0);
            player::director_advance(d_hold, 0.02);
            const bool first_held = d_hold->time == 2.0 && !t_hold->active_self();
            player::director_advance(d_hold, 0.02);
            expect(first_held && d_hold->time == d_hold->duration && t_hold->active_self(),
                   "no-eval Hold: first advance holds at clipEnd (target off), second clamps to duration (target on)");
            player::director_stop(d_hold);
            player::flush_director_post_playback();
        }

        // 8d. Negative time (-1.0) + Evaluate() + forward advance: unclamped across None/Hold/Loop, pose untouched.
        for (int32_t wrap : {2, 0, 1}) {
            GameObject* o = make_go("neg");
            GameObject* t = make_go("neg-target", false);
            Animator* na = actor("neg-actor");
            PlayableDirector* d = director(2.0, o, t, 3, 0.0, 1.0, na, walk);
            d->wrap_mode = wrap;
            player::director_play(d);
            player::director_advance(d, 0.5);
            animate();
            const bool before = t->active_self() && near(x_of(na), 0.5);
            player::director_set_time(d, -1.0);
            player::director_evaluate(d);
            const bool after_eval = d->time == -1.0 && !t->active_self() && near(x_of(na), 0.5);
            player::director_advance(d, 0.02);
            animate();
            expect(before && after_eval && near(d->time, -0.98) && !t->active_self() && near(x_of(na), 0.5),
                   "negative time: unclamped on Evaluate() and forward advance, AnimationTrack pose untouched");
            player::director_stop(d);
            player::flush_director_post_playback();
        }
    }

    // 9. Overlapping AnimationTrack clips: Unity's TrackAsset.CalculateExtrapolationTimes() suppresses
    //    post-extrapolation for clips contained in another clip and extends the outer clip to the next non-overlapping clip.
    {
        auto make_clip = [&](double start, double end, int32_t pre_mode, int32_t post_mode) {
            PlayableDirector::AnimationClipState c;
            c.start = start;
            c.end = end;
            c.pre_mode = pre_mode;
            c.post_mode = post_mode;
            c.clip_id = walk->instance_id;
            return c;
        };

        // Pass unsorted to verify sorting by start time: [12, 13], [2, 3], [0, 10] (all Hold).
        std::vector<PlayableDirector::AnimationClipState> clips = {
            make_clip(12.0, 13.0, 1, 1),
            make_clip(2.0, 3.0, 1, 1),
            make_clip(0.0, 10.0, 1, 1),
        };
        anim::calculate_extrapolation_times(clips);
        expect(near(clips[0].start, 0.0) && near(clips[0].end, 10.0) && near(clips[0].pre_time, 0.0) &&
                   near(clips[0].post_time, 2.0),
               "overlapping Hold [0,10], [2,3], [12,13]: [0,10] extends post_time to 12 (gap = 2)");
        expect(near(clips[1].start, 2.0) && near(clips[1].end, 3.0) && near(clips[1].pre_time, 0.0) &&
                   near(clips[1].post_time, 0.0),
               "overlapping Hold [0,10], [2,3], [12,13]: contained [2,3] has pre_time = 0 and post_time = 0");
        expect(near(clips[2].start, 12.0) && near(clips[2].end, 13.0) && near(clips[2].pre_time, 0.0) &&
                   std::isinf(clips[2].post_time),
               "overlapping Hold [0,10], [2,3], [12,13]: [12,13] has pre_time = 0 (preceded by Hold) and post_time = +inf");

        double local = 0.0;
        float weight = 0.0f;
        expect(!anim::timeline_clip_at(clips[1], 3.0, false, local, weight),
               "contained [2,3] with zero-length post-extrapolation does not contribute at exact end t = 3");
        expect(!anim::timeline_clip_at(clips[1], 5.0, false, local, weight),
               "contained [2,3] does not post-extrapolate into t = 5");
        expect(!anim::timeline_clip_at(clips[1], 11.0, false, local, weight),
               "contained [2,3] does not post-extrapolate into t = 11");
        expect(anim::timeline_clip_at(clips[0], 11.0, false, local, weight) && near(local, 10.0),
               "outer [0,10] post-extrapolates at t = 11 (clamped to clip duration 10)");
        expect(!anim::timeline_clip_at(clips[0], 12.0, false, local, weight) &&
                   anim::timeline_clip_at(clips[2], 12.0, false, local, weight) && near(local, 0.0),
               "outer [0,10] post-extrapolation is exclusive at gap endpoint t = 12 (only [12,13] contributes)");

        // When [0, 10] has post_mode = None (0), [12, 13] with pre_mode = Hold (1) fills the gap back to 10 (pre_time = 2),
        // while [2, 3] still gets pre_time = 0 because [0, 10] overlaps its start.
        std::vector<PlayableDirector::AnimationClipState> pre_clips = {
            make_clip(0.0, 10.0, 0, 0),
            make_clip(2.0, 3.0, 1, 0),
            make_clip(12.0, 13.0, 1, 0),
        };
        anim::calculate_extrapolation_times(pre_clips);
        expect(near(pre_clips[0].post_time, 0.0) && near(pre_clips[1].pre_time, 0.0) &&
                   near(pre_clips[2].pre_time, 2.0),
               "overlapping pre-extrapolation: [2,3] suppressed by overlap, [12,13] fills gap to nearest preceding end 10");
    }

    // 10. Transform write precedence & pre-Timeline WriteDefaultValues capture in PreLateUpdate / FixedUpdate.
    {
        auto make_trs_clip = [](const char* name, const char* path, uint32_t attr,
                                const std::vector<std::pair<float, float>>& x_keys, float y_val, float z_val,
                                float len = 1.0f) {
            auto d = std::make_shared<anim::ClipData>();
            anim::Binding b;
            b.path = path[0] ? anim::crc32(std::string(path)) : 0u;
            b.attribute = attr;
            b.type_id = 4;
            b.curves = 3;
            b.first_curve = 0;
            d->bindings.push_back(b);
            add_curve(*d, x_keys);
            add_curve(*d, {{0.0f, y_val}});
            add_curve(*d, {{0.0f, z_val}});
            if (b.path == 0 && attr == anim::kTransformPosition) {
                d->has_root_curve = true;
                d->root_binding = 0;
            }
            d->start = 0.0f;
            d->stop = len;
            auto* c = new AnimationClip();
            c->name = name;
            c->length = len;
            c->data = std::move(d);
            return c;
        };

        auto make_two_state_ctrl = [](AnimationClip* default_clip, AnimationClip* unplayed_clip, bool wd = true) {
            anim::State s0;
            s0.name_hash = anim::crc32(std::string("Idle"));
            s0.full_path_hash = anim::crc32(std::string("Base Layer.Idle"));
            s0.write_defaults = wd;
            s0.blend_tree_index = {0};
            anim::BlendTree t0;
            anim::BlendNode leaf0;
            leaf0.clip_index = 0;
            t0.nodes.push_back(leaf0);
            s0.blend_trees.push_back(t0);

            anim::State s1;
            s1.name_hash = anim::crc32(std::string("Other"));
            s1.full_path_hash = anim::crc32(std::string("Base Layer.Other"));
            s1.write_defaults = wd;
            s1.blend_tree_index = {0};
            anim::BlendTree t1;
            anim::BlendNode leaf1;
            leaf1.clip_index = 1;
            t1.nodes.push_back(leaf1);
            s1.blend_trees.push_back(t1);

            anim::StateMachine sm;
            sm.states = {s0, s1};
            auto* c = new RuntimeAnimatorController(ClassID::AnimatorController);
            c->clips = {default_clip, unplayed_clip};
            auto cd = std::make_shared<anim::ControllerData>();
            cd->state_machines = {sm};
            cd->layers = {anim::Layer{}};
            c->data = std::move(cd);
            return c;
        };

        // 10a. Inactive Parent activated by ActivationTrack + AnimationTrack moving ChildEarly & ChildLate from -4.87
        //      to -1.67, while Child controllers have WriteDefaultValues=true (rest pose -2.18), unplayed <root> pos,
        //      and active <root> scale.x = 2. Also includes an applyRootMotion=true child.
        {
            AnimationClip* scale_clip = make_trs_clip("Scale2", "", anim::kTransformScale, {{0.0f, 2.0f}}, 1.0f, 1.0f);
            AnimationClip* unplayed_pos = make_trs_clip("UnplayedPos", "", anim::kTransformPosition, {{0.0f, 99.0f}}, 0.0f, 0.0f);
            RuntimeAnimatorController* wd_ctrl = make_two_state_ctrl(scale_clip, unplayed_pos, true);

            AnimationClip* rm_walk = make_trs_clip("RmWalk", "", anim::kTransformPosition, {{0.0f, 0.0f}, {1.0f, 10.0f}}, 0.0f, 0.0f);
            RuntimeAnimatorController* rm_ctrl = idle_controller();
            rm_ctrl->clips[0] = rm_walk;

            // Build timeline clip driving ChildEarly, ChildLate, and ChildRM localPosition.
            auto tl_data = std::make_shared<anim::ClipData>();
            const char* names[3] = {"ChildEarly", "ChildLate", "ChildRM"};
            for (int i = 0; i < 3; i++) {
                anim::Binding b;
                b.path = anim::crc32(std::string(names[i]));
                b.attribute = anim::kTransformPosition;
                b.type_id = 4;
                b.curves = 3;
                b.first_curve = uint32_t(i * 3);
                tl_data->bindings.push_back(b);
                if (i < 2) add_curve(*tl_data, {{0.0f, -4.87f}, {0.5f, -1.67f}, {1.0f, -1.67f}});
                else add_curve(*tl_data, {{0.0f, -3.5f}, {1.0f, -3.5f}});
                add_curve(*tl_data, {{0.0f, 0.52f}});
                add_curve(*tl_data, {{0.0f, 0.0f}});
            }
            tl_data->start = 0.0f;
            tl_data->stop = 1.0f;
            auto* tl_clip = new AnimationClip();
            tl_clip->name = "RecordedMove";
            tl_clip->length = 1.0f;
            tl_clip->data = std::move(tl_data);

            GameObject* owner = make_go("tx-prec-owner");
            GameObject* child_early = make_go("ChildEarly", true);
            child_early->transform()->set_local_position({-2.18f, 0.73f, 0.0f});
            auto* early_anim = new Animator();
            early_anim->controller = wd_ctrl;
            child_early->add_component(early_anim);
            early_anim->ensure_initialized();

            GameObject* parent = make_go("Parent", true);
            auto* parent_anim = new Animator();
            parent->add_component(parent_anim);
            parent_anim->ensure_initialized();
            child_early->transform()->set_parent(parent->transform(), false);

            GameObject* child_late = make_go("ChildLate", true);
            child_late->transform()->set_parent(parent->transform(), false);
            child_late->transform()->set_local_position({-2.18f, 0.73f, 0.0f});
            auto* late_anim = new Animator();
            late_anim->controller = wd_ctrl;
            child_late->add_component(late_anim);
            late_anim->ensure_initialized();

            GameObject* child_rm = make_go("ChildRM", true);
            child_rm->transform()->set_parent(parent->transform(), false);
            auto* rm_anim = new Animator();
            rm_anim->apply_root_motion = true;
            rm_anim->controller = rm_ctrl;
            child_rm->add_component(rm_anim);
            rm_anim->ensure_initialized();

            player::set_active(parent, false);

            PlayableDirector* pd = director(1.0, owner, parent, 3 /* LeaveAsIs */, 0.0, 1.0, parent_anim, tl_clip);
            player::director_play(pd);
            anim::update(0.02f, 0.02f, 1.0f);
            expect(near(child_early->transform()->local_position.x, -4.87f) &&
                       near(child_late->transform()->local_position.x, -4.87f) &&
                       near(child_early->transform()->local_scale.x, 2.0f) &&
                       near(child_late->transform()->local_scale.x, 2.0f) &&
                       near(child_rm->transform()->local_position.x, -3.5f),
                   "tx-prec: frame 0 Timeline wins on Child <root> Position (both orders + rootMotion) while Child Scale applies");

            player::director_advance(pd, 0.5);
            anim::update(0.02f, 0.02f, 1.0f);
            expect(near(child_early->transform()->local_position.x, -1.67f) &&
                       near(child_late->transform()->local_position.x, -1.67f) &&
                       near(child_rm->transform()->local_position.x, -3.5f),
                   "tx-prec: Timeline moves Child to -1.67 without Child WriteDefaultValues overwriting it");

            // Hold same pose across another tick (exercises unchanged-write skip paths).
            player::director_advance(pd, 0.1);
            anim::update(0.02f, 0.02f, 1.0f);
            expect(near(child_early->transform()->local_position.x, -1.67f) &&
                       near(child_late->transform()->local_position.x, -1.67f),
                   "tx-prec: held Timeline pose stays in effect on subsequent frames");

            // Stopping Timeline must immediately restore Child's pre-Timeline scene rest pose (-2.18, NOT -4.87).
            player::director_stop(pd);
            player::flush_director_post_playback();
            anim::update(0.02f, 0.02f, 1.0f);
            expect(near(child_early->transform()->local_position.x, -2.18f) &&
                       near(child_late->transform()->local_position.x, -2.18f) &&
                       near(child_early->transform()->local_scale.x, 2.0f),
                   "tx-prec: Stop immediately hands <root> back to Child and restores pre-Timeline rest pose -2.18");
        }

        // 10b. Parent Timeline writing Child/Sub at t=0 vs Child Controller WriteDefaultValues on Sub:
        //      Child captures scene rest pose (-2.18) AND Child Controller beats Parent Timeline on non-root Child/Sub.
        {
            AnimationClip* empty_clip = idle_controller()->clips[0];
            AnimationClip* unplayed_sub = make_trs_clip("UnplayedSub", "Sub", anim::kTransformPosition, {{0.0f, 99.0f}}, 0.0f, 0.0f);
            RuntimeAnimatorController* sub_wd_ctrl = make_two_state_ctrl(empty_clip, unplayed_sub, true);

            AnimationClip* tl_sub_clip = make_trs_clip("TlSub", "Child/Sub", anim::kTransformPosition, {{0.0f, -4.87f}}, 0.0f, 0.0f);

            GameObject* owner = make_go("tx-sub-owner");
            GameObject* parent = make_go("Parent", true);
            auto* parent_anim = new Animator();
            parent->add_component(parent_anim);
            parent_anim->ensure_initialized();
            GameObject* child = make_go("Child", true);
            child->transform()->set_parent(parent->transform(), false);
            auto* child_anim = new Animator();
            child_anim->controller = sub_wd_ctrl;
            child->add_component(child_anim);
            child_anim->ensure_initialized();
            GameObject* sub = make_go("Sub", true);
            sub->transform()->set_parent(child->transform(), false);
            sub->transform()->set_local_position({-2.18f, 0.0f, 0.0f});
            player::set_active(parent, false);

            PlayableDirector* pd = director(1.0, owner, parent, 3, 0.0, 1.0, parent_anim, tl_sub_clip);
            player::director_play(pd);
            anim::update(0.02f, 0.02f, 1.0f);
            expect(near(sub->transform()->local_position.x, -2.18f),
                   "tx-sub: Child Controller captures pre-Timeline rest pose -2.18 and beats Parent Timeline on Child/Sub");
            player::director_stop(pd);
            player::flush_director_post_playback();
        }

        // 10c. Parent Controller vs Child Controller on <root> and Child/Sub in both creation orders,
        //      including AnimatePhysics (update_fixed) and disable handoff.
        for (int fixed_mode = 0; fixed_mode < 2; fixed_mode++) {
            auto p_data = std::make_shared<anim::ClipData>();
            {
                anim::Binding b0;
                b0.path = anim::crc32(std::string("Child"));
                b0.attribute = anim::kTransformPosition;
                b0.type_id = 4;
                b0.curves = 3;
                b0.first_curve = 0;
                p_data->bindings.push_back(b0);
                add_curve(*p_data, {{0.0f, 55.0f}});
                add_curve(*p_data, {{0.0f, 0.0f}});
                add_curve(*p_data, {{0.0f, 0.0f}});

                anim::Binding b1;
                b1.path = anim::crc32(std::string("Child/Sub"));
                b1.attribute = anim::kTransformPosition;
                b1.type_id = 4;
                b1.curves = 3;
                b1.first_curve = 3;
                p_data->bindings.push_back(b1);
                add_curve(*p_data, {{0.0f, 55.0f}});
                add_curve(*p_data, {{0.0f, 0.0f}});
                add_curve(*p_data, {{0.0f, 0.0f}});
                p_data->start = 0.0f;
                p_data->stop = 1.0f;
            }
            auto* p_clip = new AnimationClip();
            p_clip->name = "ParentPos55";
            p_clip->length = 1.0f;
            p_clip->data = std::move(p_data);
            RuntimeAnimatorController* p_ctrl = idle_controller();
            p_ctrl->clips[0] = p_clip;

            auto c_data = std::make_shared<anim::ClipData>();
            {
                anim::Binding b0;
                b0.path = 0;
                b0.attribute = anim::kTransformPosition;
                b0.type_id = 4;
                b0.curves = 3;
                b0.first_curve = 0;
                c_data->bindings.push_back(b0);
                add_curve(*c_data, {{0.0f, 70.0f}});
                add_curve(*c_data, {{0.0f, 0.0f}});
                add_curve(*c_data, {{0.0f, 0.0f}});

                anim::Binding b1;
                b1.path = 0;
                b1.attribute = anim::kTransformScale;
                b1.type_id = 4;
                b1.curves = 3;
                b1.first_curve = 3;
                c_data->bindings.push_back(b1);
                add_curve(*c_data, {{0.0f, 2.5f}});
                add_curve(*c_data, {{0.0f, 1.0f}});
                add_curve(*c_data, {{0.0f, 1.0f}});

                anim::Binding b2;
                b2.path = anim::crc32(std::string("Sub"));
                b2.attribute = anim::kTransformPosition;
                b2.type_id = 4;
                b2.curves = 3;
                b2.first_curve = 6;
                c_data->bindings.push_back(b2);
                add_curve(*c_data, {{0.0f, 70.0f}});
                add_curve(*c_data, {{0.0f, 0.0f}});
                add_curve(*c_data, {{0.0f, 0.0f}});
                c_data->start = 0.0f;
                c_data->stop = 1.0f;
            }
            auto* c_clip = new AnimationClip();
            c_clip->name = "ChildPos70";
            c_clip->length = 1.0f;
            c_clip->data = std::move(c_data);
            RuntimeAnimatorController* c_ctrl = idle_controller();
            c_ctrl->clips[0] = c_clip;

            // Pair A: Parent created before Child.
            GameObject* pa = make_go("CtrlParentEarly");
            auto* pa_anim = new Animator();
            pa_anim->controller = p_ctrl;
            pa_anim->update_mode = fixed_mode;
            pa->add_component(pa_anim);
            GameObject* ca = make_go("Child");
            ca->transform()->set_parent(pa->transform(), false);
            auto* ca_anim = new Animator();
            ca_anim->controller = c_ctrl;
            ca_anim->update_mode = fixed_mode;
            ca->add_component(ca_anim);
            GameObject* sa = make_go("Sub");
            sa->transform()->set_parent(ca->transform(), false);

            // Pair B: Child created before Parent.
            GameObject* cb = make_go("Child");
            auto* cb_anim = new Animator();
            cb_anim->controller = c_ctrl;
            cb_anim->update_mode = fixed_mode;
            cb->add_component(cb_anim);
            GameObject* sb = make_go("Sub");
            sb->transform()->set_parent(cb->transform(), false);
            GameObject* pb = make_go("CtrlParentLate");
            auto* pb_anim = new Animator();
            pb_anim->controller = p_ctrl;
            pb_anim->update_mode = fixed_mode;
            pb->add_component(pb_anim);
            cb->transform()->set_parent(pb->transform(), false);

            auto tick = [&]() {
                if (fixed_mode) anim::update_fixed(0.02f, 1.0f);
                else anim::update(0.02f, 0.02f, 1.0f);
            };

            tick();
            tick();  // second tick checks unchanged-write skip stability
            expect(near(ca->transform()->local_position.x, 55.0f) && near(sa->transform()->local_position.x, 70.0f) &&
                       near(ca->transform()->local_scale.x, 2.5f) && near(cb->transform()->local_position.x, 55.0f) &&
                       near(sb->transform()->local_position.x, 55.0f) && near(cb->transform()->local_scale.x, 2.5f),
                   fixed_mode ? "ctrl-vs-ctrl (AnimatePhysics): Parent wins on <root> in both orders while Child/Sub follows creation order and Scale applies"
                              : "ctrl-vs-ctrl (Normal): Parent wins on <root> in both orders while Child/Sub follows creation order and Scale applies");

            player::set_behaviour_enabled(pa_anim, false);
            player::set_behaviour_enabled(pb_anim, false);
            tick();
            expect(near(ca->transform()->local_position.x, 70.0f) && near(sa->transform()->local_position.x, 70.0f) &&
                       near(cb->transform()->local_position.x, 70.0f) && near(sb->transform()->local_position.x, 70.0f),
                   fixed_mode ? "ctrl-vs-ctrl (AnimatePhysics): disabling Parent immediately hands Child & Child/Sub to Child"
                              : "ctrl-vs-ctrl (Normal): disabling Parent immediately hands Child & Child/Sub to Child");

            player::set_active(pa, false);
            player::set_active(pb, false);
            tick();
        }

        // 10d. keepAnimatorStateOnDisable=true preserves original rest defaults across Animator disable +
        //      GameObject deactivation (must not be mistaken for a speculative prebind).
        {
            AnimationClip* pos7_clip = make_trs_clip("KeepPos7", "", anim::kTransformPosition, {{0.0f, 7.0f}}, 0.0f, 0.0f);
            AnimationClip* scale2_clip = make_trs_clip("KeepScale2", "", anim::kTransformScale, {{0.0f, 2.0f}}, 1.0f, 1.0f);
            RuntimeAnimatorController* keep_ctrl = make_two_state_ctrl(pos7_clip, scale2_clip, true);

            GameObject* go = make_go("KeepStateTarget");
            go->transform()->set_local_position({-2.18f, 0.0f, 0.0f});
            auto* a = new Animator();
            a->controller = keep_ctrl;
            a->keep_state_on_disable = true;
            a->write_defaults_on_disable = false;
            go->add_component(a);

            anim::update(0.02f, 0.02f, 1.0f);
            expect(near(go->transform()->local_position.x, 7.0f),
                   "keep-state: initial evaluation animates position to 7.0");

            // Disable Animator -> update runs note_inactive() (was_active=false, revalidate=true, bound stays true).
            player::set_behaviour_enabled(a, false);
            anim::update(0.02f, 0.02f, 1.0f);
            // Deactivate GameObject -> activity hook must NOT drop kept bindings (prebound_only is false).
            player::set_active(go, false);
            anim::update(0.02f, 0.02f, 1.0f);

            // Re-enable both and switch to state that writes defaults for localPosition.x.
            player::set_active(go, true);
            player::set_behaviour_enabled(a, true);
            anim::play(a, int32_t(anim::crc32(std::string("Other"))), 0, 0.0f, false);
            anim::update(0.02f, 0.02f, 1.0f);
            expect(near(go->transform()->local_position.x, -2.18f) && near(go->transform()->local_scale.x, 2.0f),
                   "keep-state: original rest pose -2.18 is preserved after Animator disable + GO deactivate");

            player::set_active(go, false);
            anim::update(0.02f, 0.02f, 1.0f);
        }

        // 10e. Controller-only (no Timeline) WriteDefaultValues capture is creation-order independent in both
        //      Normal and AnimatePhysics modes: disabling Parent restores Child's rest pose -2.18 (not 55.0).
        for (int fixed_mode = 0; fixed_mode < 2; fixed_mode++) {
            AnimationClip* p_clip = make_trs_clip("CtrlWdParent55", "Child", anim::kTransformPosition, {{0.0f, 55.0f}}, 0.0f, 0.0f);
            RuntimeAnimatorController* p_ctrl = idle_controller();
            p_ctrl->clips[0] = p_clip;

            AnimationClip* scale2_clip = make_trs_clip("CtrlWdScale2", "", anim::kTransformScale, {{0.0f, 2.0f}}, 1.0f, 1.0f);
            AnimationClip* unplayed_pos = make_trs_clip("CtrlWdUnplayedPos", "", anim::kTransformPosition, {{0.0f, 99.0f}}, 0.0f, 0.0f);
            RuntimeAnimatorController* c_ctrl = make_two_state_ctrl(scale2_clip, unplayed_pos, true);

            // Pair A: Parent Animator created BEFORE Child Animator.
            GameObject* pa = make_go("CtrlWdParentEarly");
            GameObject* ca = make_go("Child");
            ca->transform()->set_parent(pa->transform(), false);
            ca->transform()->set_local_position({-2.18f, 0.0f, 0.0f});
            auto* pa_anim = new Animator();
            pa_anim->controller = p_ctrl;
            pa_anim->update_mode = fixed_mode;
            pa->add_component(pa_anim);
            auto* ca_anim = new Animator();
            ca_anim->controller = c_ctrl;
            ca_anim->update_mode = fixed_mode;
            ca->add_component(ca_anim);

            // Pair B: Child Animator created BEFORE Parent Animator.
            GameObject* pb = make_go("CtrlWdParentLate");
            GameObject* cb = make_go("Child");
            cb->transform()->set_parent(pb->transform(), false);
            cb->transform()->set_local_position({-2.18f, 0.0f, 0.0f});
            auto* cb_anim = new Animator();
            cb_anim->controller = c_ctrl;
            cb_anim->update_mode = fixed_mode;
            cb->add_component(cb_anim);
            auto* pb_anim = new Animator();
            pb_anim->controller = p_ctrl;
            pb_anim->update_mode = fixed_mode;
            pb->add_component(pb_anim);

            auto tick = [&]() {
                if (fixed_mode) anim::update_fixed(0.02f, 1.0f);
                else anim::update(0.02f, 0.02f, 1.0f);
            };

            tick();
            tick();
            expect(near(ca->transform()->local_position.x, 55.0f) && near(ca->transform()->local_scale.x, 2.0f) &&
                       near(cb->transform()->local_position.x, 55.0f) && near(cb->transform()->local_scale.x, 2.0f),
                   fixed_mode ? "ctrl-wd-default (AnimatePhysics): Parent drives Child to 55 in both orders"
                              : "ctrl-wd-default (Normal): Parent drives Child to 55 in both orders");

            player::set_behaviour_enabled(pa_anim, false);
            player::set_behaviour_enabled(pb_anim, false);
            tick();
            expect(near(ca->transform()->local_position.x, -2.18f) && near(cb->transform()->local_position.x, -2.18f),
                   fixed_mode ? "ctrl-wd-default (AnimatePhysics): disabling Parent restores scene rest pose -2.18 in both orders"
                              : "ctrl-wd-default (Normal): disabling Parent restores scene rest pose -2.18 in both orders");

            player::set_active(pa, false);
            player::set_active(pb, false);
            tick();
        }

        // 10f. writeDefaultValuesOnDisable on a previously running Child disabled on the same frame an ancestor
        //      Timeline or Controller claims Child.localPosition (matches Unity 6000.3.23f1 golden: disable frame
        //      writes -2.18, next frame ancestor takes over with -1.67 / 55.0).
        {
            AnimationClip* child7 = make_trs_clip("DisChild7", "", anim::kTransformPosition, {{0.0f, 7.0f}}, 0.0f, 0.0f);
            RuntimeAnimatorController* child_ctrl = idle_controller();
            child_ctrl->clips[0] = child7;

            // Timeline case: Parent Timeline starts on frame 4 setting Child.m_IsActive=0 & localPosition.x=-1.67.
            auto tl_data = std::make_shared<anim::ClipData>();
            {
                anim::Binding b0;
                b0.path = anim::crc32(std::string("Child"));
                b0.attribute = anim::kTransformPosition;
                b0.type_id = 4;
                b0.curves = 3;
                b0.first_curve = 0;
                tl_data->bindings.push_back(b0);
                add_curve(*tl_data, {{0.0f, -1.67f}, {1.0f, -1.67f}});
                add_curve(*tl_data, {{0.0f, 0.0f}});
                add_curve(*tl_data, {{0.0f, 0.0f}});

                anim::Binding b1;
                b1.path = anim::crc32(std::string("Child"));
                b1.attribute = anim::crc32(std::string("m_IsActive"));
                b1.type_id = 1;
                b1.curves = 1;
                b1.first_curve = 3;
                tl_data->bindings.push_back(b1);
                add_curve(*tl_data, {{0.0f, 0.0f}, {1.0f, 0.0f}});
                tl_data->start = 0.0f;
                tl_data->stop = 1.0f;
            }
            auto* tl_clip = new AnimationClip();
            tl_clip->name = "DisTlParent";
            tl_clip->length = 1.0f;
            tl_clip->data = std::move(tl_data);

            GameObject* owner = make_go("dis-claimed-owner");
            GameObject* tl_parent = make_go("DisTlParent");
            auto* tl_parent_anim = new Animator();
            tl_parent->add_component(tl_parent_anim);
            GameObject* tl_child = make_go("Child");
            tl_child->transform()->set_parent(tl_parent->transform(), false);
            tl_child->transform()->set_local_position({-2.18f, 0.0f, 0.0f});
            auto* tl_child_anim = new Animator();
            tl_child_anim->controller = child_ctrl;
            tl_child_anim->write_defaults_on_disable = true;
            tl_child_anim->keep_state_on_disable = false;
            tl_child->add_component(tl_child_anim);

            // Controller case: Parent Controller holds Child active at 33 until t>=0.08, then sets active=0 & 55.
            auto ctrl_data = std::make_shared<anim::ClipData>();
            {
                anim::Binding b0;
                b0.path = anim::crc32(std::string("Child"));
                b0.attribute = anim::kTransformPosition;
                b0.type_id = 4;
                b0.curves = 3;
                b0.first_curve = 0;
                ctrl_data->bindings.push_back(b0);
                add_curve(*ctrl_data, {{0.0f, 33.0f}, {0.079f, 33.0f}, {0.08f, 55.0f}, {1.0f, 55.0f}});
                add_curve(*ctrl_data, {{0.0f, 0.0f}});
                add_curve(*ctrl_data, {{0.0f, 0.0f}});

                anim::Binding b1;
                b1.path = anim::crc32(std::string("Child"));
                b1.attribute = anim::crc32(std::string("m_IsActive"));
                b1.type_id = 1;
                b1.curves = 1;
                b1.first_curve = 3;
                ctrl_data->bindings.push_back(b1);
                add_curve(*ctrl_data, {{0.0f, 1.0f}, {0.079f, 1.0f}, {0.08f, 0.0f}, {1.0f, 0.0f}});
                ctrl_data->start = 0.0f;
                ctrl_data->stop = 1.0f;
            }
            auto* ctrl_clip = new AnimationClip();
            ctrl_clip->name = "DisCtrlParent";
            ctrl_clip->length = 1.0f;
            ctrl_clip->data = std::move(ctrl_data);
            RuntimeAnimatorController* p_ctrl = idle_controller();
            p_ctrl->clips[0] = ctrl_clip;

            // Controller case A: Parent created BEFORE Child.
            GameObject* ctrl_parent = make_go("DisCtrlParent");
            auto* ctrl_parent_anim = new Animator();
            ctrl_parent_anim->controller = p_ctrl;
            ctrl_parent->add_component(ctrl_parent_anim);
            GameObject* ctrl_child = make_go("Child");
            ctrl_child->transform()->set_parent(ctrl_parent->transform(), false);
            ctrl_child->transform()->set_local_position({-2.18f, 0.0f, 0.0f});
            auto* ctrl_child_anim = new Animator();
            ctrl_child_anim->controller = child_ctrl;
            ctrl_child_anim->write_defaults_on_disable = true;
            ctrl_child_anim->keep_state_on_disable = false;
            ctrl_child->add_component(ctrl_child_anim);

            // Controller case B: Child created BEFORE Parent (exercises mid-pass note_inactive flush).
            GameObject* ctrl_parent_late = make_go("DisCtrlParentLate");
            GameObject* ctrl_child_early = make_go("Child");
            ctrl_child_early->transform()->set_parent(ctrl_parent_late->transform(), false);
            ctrl_child_early->transform()->set_local_position({-2.18f, 0.0f, 0.0f});
            auto* ctrl_child_early_anim = new Animator();
            ctrl_child_early_anim->controller = child_ctrl;
            ctrl_child_early_anim->write_defaults_on_disable = true;
            ctrl_child_early_anim->keep_state_on_disable = false;
            ctrl_child_early->add_component(ctrl_child_early_anim);
            auto* ctrl_parent_late_anim = new Animator();
            ctrl_parent_late_anim->controller = p_ctrl;
            ctrl_parent_late->add_component(ctrl_parent_late_anim);

            PlayableDirector* pd = director(1.0, owner, tl_parent, 3, 0.0, 1.0, tl_parent_anim, tl_clip);

            // First 3 ticks (t = 0.02, 0.04, 0.06): all children active (tl_child at 7.0, ctrl children at 33.0).
            for (int f = 0; f < 3; f++) anim::update(0.02f, 0.02f, 1.0f);
            expect(tl_child->active_self() && near(tl_child->transform()->local_position.x, 7.0f) &&
                       ctrl_child->active_self() && near(ctrl_child->transform()->local_position.x, 33.0f) &&
                       ctrl_child_early->active_self() && near(ctrl_child_early->transform()->local_position.x, 33.0f),
                   "disable-while-claimed: active frames hold child/parent poses before disable");

            // 4th tick (t = 0.08): Timeline starts & Parent Controllers cross t=0.08 -> deactivate Child & write new pos.
            player::director_play(pd);
            anim::update(0.02f, 0.02f, 1.0f);
            expect(!tl_child->active_self() && near(tl_child->transform()->local_position.x, -2.18f) &&
                       !ctrl_child->active_self() && near(ctrl_child->transform()->local_position.x, -2.18f) &&
                       !ctrl_child_early->active_self() && near(ctrl_child_early->transform()->local_position.x, -2.18f),
                   "disable-while-claimed: disable frame writes rest default -2.18 in both orders (matching Unity)");

            // Frame 5: ancestor writes take over (-1.67 for Timeline, 55.0 for Controllers).
            player::director_advance(pd, 0.02);
            anim::update(0.02f, 0.02f, 1.0f);
            expect(!tl_child->active_self() && near(tl_child->transform()->local_position.x, -1.67f) &&
                       !ctrl_child->active_self() && near(ctrl_child->transform()->local_position.x, 55.0f) &&
                       !ctrl_child_early->active_self() && near(ctrl_child_early->transform()->local_position.x, 55.0f),
                   "disable-while-claimed: next frame ancestor takes over (-1.67 / 55.0)");

            player::director_stop(pd);
            player::flush_director_post_playback();
            player::set_active(tl_parent, false);
            player::set_active(ctrl_parent, false);
            player::set_active(ctrl_parent_late, false);
            anim::update(0.02f, 0.02f, 1.0f);
        }

        // 10g. Controller-only waking kept Animator with newly attached Sub (no Timeline in scene):
        //      earlier-created Parent Controller must not poison Sub's default on either Normal or AnimatePhysics.
        for (int fixed_mode = 0; fixed_mode < 2; fixed_mode++) {
            AnimationClip* parent_sub_clip = make_trs_clip("KeptWakeParentSub", "Child/Sub", anim::kTransformPosition,
                                                           {{0.0f, 55.0f}}, 0.0f, 0.0f);
            RuntimeAnimatorController* parent_sub_ctrl = idle_controller();
            parent_sub_ctrl->clips[0] = parent_sub_clip;

            AnimationClip* child_sub_clip = make_trs_clip("KeptWakeChildSub", "Sub", anim::kTransformPosition,
                                                          {{0.0f, 70.0f}}, 0.0f, 0.0f);
            RuntimeAnimatorController* child_sub_ctrl = idle_controller();
            child_sub_ctrl->clips[0] = child_sub_clip;

            for (int parent_first = 0; parent_first < 2; parent_first++) {
                GameObject* parent = make_go(parent_first ? "KWParentFirst" : "KWParentSecond");
                GameObject* child = make_go("Child");
                child->transform()->set_parent(parent->transform(), false);
                Animator* p_anim = nullptr;
                Animator* c_anim = nullptr;
                auto make_p = [&]() {
                    p_anim = new Animator();
                    p_anim->controller = parent_sub_ctrl;
                    p_anim->update_mode = fixed_mode;
                    parent->add_component(p_anim);
                };
                auto make_c = [&]() {
                    c_anim = new Animator();
                    c_anim->controller = child_sub_ctrl;
                    c_anim->update_mode = fixed_mode;
                    c_anim->keep_state_on_disable = true;
                    child->add_component(c_anim);
                };
                if (parent_first) { make_p(); make_c(); } else { make_c(); make_p(); }

                auto tick = [&]() {
                    if (fixed_mode) anim::update_fixed(0.02f, 1.0f);
                    else anim::update(0.02f, 0.02f, 1.0f);
                };

                // Initial evaluation without Sub, then sleep child Animator.
                tick();
                player::set_behaviour_enabled(c_anim, false);
                tick();

                // Attach Sub at x = 1 while child Animator sleeps, rebind parent so it writes Sub=55, then wake child.
                GameObject* sub = make_go("Sub");
                sub->transform()->set_parent(child->transform(), false);
                sub->transform()->set_local_position({1.0f, 0.0f, 0.0f});
                anim::rebind(p_anim);
                player::set_behaviour_enabled(c_anim, true);
                tick();

                // Parent first -> Child ran second (70); Child first -> Parent ran second (55).
                expect(near(sub->transform()->local_position.x, parent_first ? 70.0f : 55.0f),
                       parent_first ? "kept-ctrl-wake: Parent-first evaluates Child Sub to 70"
                                    : "kept-ctrl-wake: Child-first evaluates Parent Sub to 55");
                anim::write_defaults(c_anim);
                expect(near(sub->transform()->local_position.x, 1.0f),
                       parent_first ? "kept-ctrl-wake: Parent-first waking kept Child restores Sub default 1 (not 55)"
                                    : "kept-ctrl-wake: Child-first waking kept Child restores Sub default 1");

                player::set_active(parent, false);
                tick();
            }
        }
    }

    // -----------------------------------------------------------------------------------------------------------------
    // TimeUtility.GetAnimationClipLength parity (infinite clip duration precision, empty clips, tie-to-even rounding).
    {
        expect(player::timeline_animation_clip_length(nullptr) == 0.0, "clip length: null clip -> 0");

        auto* empty_no_data = new AnimationClip();
        empty_no_data->length = 1.0f;
        empty_no_data->sample_rate = 60.0f;
        expect(player::timeline_animation_clip_length(empty_no_data) == 0.0,
               "clip length: empty clip (no ClipData, length 1.0) -> 0");

        auto* empty_with_data = new AnimationClip();
        empty_with_data->length = 1.0f;
        empty_with_data->sample_rate = 60.0f;
        empty_with_data->data = std::make_shared<anim::ClipData>();
        expect(player::timeline_animation_clip_length(empty_with_data) == 0.0,
               "clip length: empty clip (empty bindings and events, length 1.0) -> 0");

        // Non-empty clips at 60 fps and 24 fps where float32 length rounds up past double(N) / fps.
        auto make_non_empty = [](float len, float fps) {
            auto* c = new AnimationClip();
            c->length = len;
            c->sample_rate = fps;
            auto d = std::make_shared<anim::ClipData>();
            anim::Event ev;
            ev.time = 0.0f;
            ev.function = "Tick";
            d->events.push_back(ev);
            c->data = std::move(d);
            return c;
        };

        AnimationClip* c55 = make_non_empty(55.0f / 60.0f, 60.0f);
        expect(player::timeline_animation_clip_length(c55) == 55.0 / 60.0,
               "clip length: 55/60 @ 60fps snaps to exact double(55)/60");
        expect(player::timeline_asset_duration(0, 0.0, player::timeline_animation_clip_length(c55)) < 55.0 / 60.0,
               "clip length: BasedOnClips duration stays 1 tick before 55/60 activation clip end");

        AnimationClip* c2186 = make_non_empty(2186.0f / 60.0f, 60.0f);
        expect(player::timeline_animation_clip_length(c2186) == 2186.0 / 60.0,
               "clip length: 2186/60 @ 60fps snaps to exact double(2186)/60");
        expect(player::timeline_asset_duration(0, 0.0, player::timeline_animation_clip_length(c2186)) < 2186.0 / 60.0,
               "clip length: BasedOnClips duration stays 1 tick before 2186/60 activation clip end");

        AnimationClip* c29 = make_non_empty(29.0f / 24.0f, 24.0f);
        expect(player::timeline_animation_clip_length(c29) == 29.0 / 24.0,
               "clip length: 29/24 @ 24fps snaps to exact double(29)/24");

        // IEEE round-to-nearest-even midpoints (matching C# Mathf.Round(float)).
        AnimationClip* tie_even_down = make_non_empty(2.5f / 10.0f, 10.0f);
        expect(player::timeline_animation_clip_length(tie_even_down) == 2.0 / 10.0,
               "clip length: 2.5 frames ties to even (2)");
        AnimationClip* tie_even_up = make_non_empty(3.5f / 10.0f, 10.0f);
        expect(player::timeline_animation_clip_length(tie_even_up) == 4.0 / 10.0,
               "clip length: 3.5 frames ties to even (4)");

        // Non-positive sample_rate falls back to double(clip->length).
        AnimationClip* zero_fps = make_non_empty(0.75f, 0.0f);
        expect(player::timeline_animation_clip_length(zero_fps) == 0.75,
               "clip length: frameRate <= 0 falls back to double(length)");
    }

    // 11. Timeline release handoff (keep_state_on_disable false vs true) and surgical SetGenericBinding /
    //     ClearGenericBinding / RebindPlayableGraphOutputs preserving sibling tracks and ActivationTrack.Revert.
    {
        auto make_const_pos_clip = [](const char* name, const char* path, float x, float len = 1.0f) {
            auto d = std::make_shared<anim::ClipData>();
            anim::Binding b;
            b.path = path[0] ? anim::crc32(std::string(path)) : 0u;
            b.attribute = anim::kTransformPosition;
            b.type_id = 4;
            b.curves = 3;
            b.first_curve = 0;
            d->bindings.push_back(b);
            add_curve(*d, {{0.0f, x}, {len, x}});
            add_curve(*d, {{0.0f, 0.0f}});
            add_curve(*d, {{0.0f, 0.0f}});
            d->start = 0.0f;
            d->stop = len;
            auto* c = new AnimationClip();
            c->name = name;
            c->length = len;
            c->data = std::move(d);
            return c;
        };

        // 11a. Continuously-enabled Animator: keep_state_on_disable=false retains outgoing Timeline pose across
        //      WriteDefaults states omitting the property; keep_state_on_disable=true restores pre-Timeline default.
        for (int keep = 0; keep < 2; keep++) {
            AnimationClip* idle_art10 = make_const_pos_clip("HandoffIdleArt10", "Art", 10.0f);
            AnimationClip* tl_art2 = make_const_pos_clip("HandoffTlArt2", "Art", 2.0f);
            AnimationClip* empty = idle_controller()->clips[0];

            anim::State s_empty;
            s_empty.name_hash = anim::crc32(std::string("Empty"));
            s_empty.full_path_hash = anim::crc32(std::string("Base Layer.Empty"));
            s_empty.write_defaults = true;
            s_empty.blend_tree_index = {0};
            anim::BlendTree t0;
            anim::BlendNode l0;
            l0.clip_index = 0;
            t0.nodes.push_back(l0);
            s_empty.blend_trees.push_back(t0);

            anim::State s_idle;
            s_idle.name_hash = anim::crc32(std::string("Idle"));
            s_idle.full_path_hash = anim::crc32(std::string("Base Layer.Idle"));
            s_idle.write_defaults = true;
            s_idle.blend_tree_index = {0};
            anim::BlendTree t1;
            anim::BlendNode l1;
            l1.clip_index = 1;
            t1.nodes.push_back(l1);
            s_idle.blend_trees.push_back(t1);

            anim::StateMachine sm;
            sm.states = {s_empty, s_idle};
            auto* ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
            ctrl->clips = {empty, idle_art10};
            auto cd = std::make_shared<anim::ControllerData>();
            cd->state_machines = {sm};
            cd->layers = {anim::Layer{}};
            ctrl->data = std::move(cd);

            GameObject* go = make_go(keep ? "HandoffKeep" : "HandoffEnabled");
            GameObject* art = make_go("Art");
            art->transform()->set_parent(go->transform(), false);
            art->transform()->set_local_position({0.0f, 0.0f, 0.0f});
            auto* a = new Animator();
            a->controller = ctrl;
            a->keep_state_on_disable = (keep != 0);
            go->add_component(a);
            a->ensure_initialized();

            anim::update(0.02f, 0.02f, 1.0f);
            expect(near(art->transform()->local_position.x, 0.0f),
                   keep ? "handoff (keep=true): initial Empty WD binds Art default 0"
                        : "handoff (keep=false): initial Empty WD binds Art default 0");

            PlayableDirector* pd = director(1.0, make_go("HandoffDir"), nullptr, 0, 0, 0, a, tl_art2);
            player::director_play(pd);
            anim::update(0.02f, 0.02f, 1.0f);
            expect(near(art->transform()->local_position.x, 2.0f),
                   keep ? "handoff (keep=true): Timeline drives Art to 2"
                        : "handoff (keep=false): Timeline drives Art to 2");

            player::director_stop(pd);
            anim::update(0.02f, 0.02f, 1.0f);
            expect(near(art->transform()->local_position.x, keep ? 0.0f : 2.0f),
                   keep ? "handoff (keep=true): Stop preserves original controller default 0 on enabled Animator"
                        : "handoff (keep=false): Stop refreshes controller defaults from scene and retains Art = 2");

            player::set_active(go, false);
            anim::update(0.02f, 0.02f, 1.0f);
        }

        // 11b. Surgical SetGenericBinding / ClearGenericBinding / RebindPlayableGraphOutputs:
        //      unbinding/rebinding Track A preserves Track B's TimelineRuntime defaults across a gap and
        //      preserves ActivationTrack.Revert initial_active, plus multi-track shared-Animator slot pruning.
        {
            AnimationClip* clip_art = make_const_pos_clip("SurgArt2", "Art", 2.0f, 1.0f);
            AnimationClip* clip_root = walk_clip();
            AnimationClip* clip_b1 = make_const_pos_clip("SurgB1", "", 5.0f, 0.2f);
            AnimationClip* clip_b2 = make_const_pos_clip("SurgB2", "", 8.0f, 0.6f);

            GameObject* owner = make_go("SurgOwner");
            GameObject* prop = make_go("SurgProp", false);
            Animator* anim_a = actor("SurgActorA");
            GameObject* art_a = make_go("Art");
            art_a->transform()->set_parent(anim_a->game_object->transform(), false);
            art_a->transform()->set_local_position({0.0f, 0.0f, 0.0f});
            Animator* anim_b = actor("SurgActorB");
            anim_b->game_object->transform()->set_local_position({1.0f, 0.0f, 0.0f});

            auto* key_a = new Object(ClassID::MonoBehaviour);
            auto* key_a2 = new Object(ClassID::MonoBehaviour);
            auto* key_b = new Object(ClassID::MonoBehaviour);
            auto* key_act = new Object(ClassID::MonoBehaviour);

            auto* pd = new PlayableDirector();
            owner->add_component(pd);
            pd->tracks_parsed = true;
            pd->duration = player::timeline_asset_duration(0, 0.0, 2.0);
            pd->wrap_mode = 0;  // Hold
            pd->update_mode = 3;
            pd->scene_bindings = {
                {key_a->instance_id, anim_a->instance_id},
                {key_a2->instance_id, anim_a->instance_id},
                {key_b->instance_id, anim_b->instance_id},
                {key_act->instance_id, prop->instance_id},
            };

            PlayableDirector::ActivationTrackState act_tr;
            act_tr.track_id = key_act->instance_id;
            act_tr.target_id = prop->instance_id;
            act_tr.post_playback_state = 2;  // Revert
            act_tr.clips.push_back({0.0, 2.0});
            pd->activation_tracks.push_back(act_tr);

            PlayableDirector::AnimationTrackState tr_a;
            tr_a.track_id = key_a->instance_id;
            tr_a.animator_id = anim_a->instance_id;
            PlayableDirector::AnimationClipState ca{};
            ca.start = 0.0;
            ca.end = 1.0;
            ca.clip_id = clip_art->instance_id;
            tr_a.layers.push_back({ca});
            pd->animation_tracks.push_back(tr_a);

            PlayableDirector::AnimationTrackState tr_a2;
            tr_a2.track_id = key_a2->instance_id;
            tr_a2.animator_id = anim_a->instance_id;
            PlayableDirector::AnimationClipState ca2{};
            ca2.start = 0.0;
            ca2.end = 2.0;
            ca2.clip_id = clip_root->instance_id;
            tr_a2.layers.push_back({ca2});
            pd->animation_tracks.push_back(tr_a2);

            PlayableDirector::AnimationTrackState tr_b;
            tr_b.track_id = key_b->instance_id;
            tr_b.animator_id = anim_b->instance_id;
            PlayableDirector::AnimationClipState cb1{};
            cb1.start = 0.0;
            cb1.end = 0.2;
            cb1.clip_id = clip_b1->instance_id;
            PlayableDirector::AnimationClipState cb2{};
            cb2.start = 0.4;
            cb2.end = 2.0;
            cb2.clip_id = clip_b2->instance_id;
            tr_b.layers.push_back({cb1, cb2});
            pd->animation_tracks.push_back(tr_b);

            player::director_play(pd);
            animate();
            expect(prop->active_self() && near(art_a->transform()->local_position.x, 2.0) && near(x_of(anim_a), 0.0) &&
                       near(x_of(anim_b), 5.0),
                   "surgical: Play activates prop (initial=false), drives Art=2, Root=0, and Track B=5");

            // Unbind key_a (Art) only: key_a2 (Root) still holds anim_a, so anim_a is NOT released,
            // but Art's exclusive slot is pruned so script writes to Art are no longer overwritten!
            player::director_set_generic_binding(pd, key_a, nullptr);
            expect(!released(anim_a) && !released(anim_b) && pd->tracks_parsed,
                   "surgical: unbinding one of two tracks targeting anim_a keeps anim_a and anim_b attached");

            art_a->transform()->set_local_position({9.0f, 0.0f, 0.0f});
            player::director_advance(pd, 0.1);
            animate();
            expect(near(art_a->transform()->local_position.x, 9.0) && near(x_of(anim_a), 0.1) &&
                       near(x_of(anim_b), 5.0),
                   "surgical: detached shared-Animator track stops driving Art (stays 9) while Root keeps animating");

            // Unbind key_a2 as well: now anim_a IS released, while anim_b & ActivationTrack stay intact!
            player::director_set_generic_binding(pd, key_a2, nullptr);
            expect(released(anim_a) && !released(anim_b) && pd->activation_tracks[0].captured_initial &&
                       !pd->activation_tracks[0].initial_active,
                   "surgical: unbinding last track on anim_a releases anim_a only, preserving anim_b and ActivationTrack.Revert");

            // Rebind key_a2 back to anim_a, then ClearGenericBinding(key_a2) mid-play (leaves live output bound until Stop).
            player::director_set_generic_binding(pd, key_a2, anim_a);
            player::director_advance(pd, 0.05);  // t = 0.15
            animate();
            expect(!released(anim_a) && near(x_of(anim_a), 0.15) && near(x_of(anim_b), 5.0),
                   "surgical: rebinding key_a2 mid-playback reattaches anim_a without disturbing anim_b");

            player::director_clear_generic_binding(pd, key_a2);
            expect(!released(anim_a) && pd->bindings_stale_on_stop,
                   "surgical: ClearGenericBinding while playing keeps live output attached until Stop/RebindOutputs");

            // Advance into Track B's gap (0.2, 0.4): anim_b must revert to original rest pose 1.0 (NOT 5.0)!
            player::director_advance(pd, 0.15);  // t = 0.30
            animate();
            expect(near(x_of(anim_b), 1.0),
                   "surgical: Track B retains original pre-Play rest pose 1.0 in clip gap after Track A rebinds");

            // Stop: prop must revert to initial_active = false, and deferred ClearGenericBinding takes effect.
            player::director_stop(pd);
            player::flush_director_post_playback();
            expect(!prop->active_self() && pd->animation_tracks[1].animator_id == 0 && !pd->bindings_stale_on_stop,
                   "surgical: Stop reverts ActivationTrack to initial_active=false and syncs deferred ClearGenericBinding");
        }

        // 11c. Reentrant rebinding during pose application: Track A's m_IsActive=0 triggers a callback that
        //      unbinds Track B mid-Evaluate(); Track B must NOT receive the stale pose or be stranded on Stop().
        {
            auto deact_data = std::make_shared<anim::ClipData>();
            anim::Binding b;
            b.path = anim::crc32(std::string("Trigger"));
            b.attribute = anim::crc32(std::string("m_IsActive"));
            b.type_id = 1;
            b.curves = 1;
            b.first_curve = 0;
            deact_data->bindings.push_back(b);
            add_curve(*deact_data, {{0.0f, 0.0f}, {1.0f, 0.0f}});
            deact_data->start = 0.0f;
            deact_data->stop = 1.0f;
            auto* deact_clip = new AnimationClip();
            deact_clip->name = "ReentrantDeact";
            deact_clip->length = 1.0f;
            deact_clip->data = std::move(deact_data);

            GameObject* owner = make_go("ReentrantOwner");
            Animator* anim_a = actor("ReentrantA");
            GameObject* trigger = make_go("Trigger", true);
            trigger->add_component(new Animator());
            trigger->transform()->set_parent(anim_a->game_object->transform(), false);
            Animator* anim_b = actor("ReentrantB");
            anim_b->game_object->transform()->set_local_position({5.0f, 0.0f, 0.0f});

            auto* key_a = new Object(ClassID::MonoBehaviour);
            auto* key_b = new Object(ClassID::MonoBehaviour);
            auto* pd = new PlayableDirector();
            owner->add_component(pd);
            pd->tracks_parsed = true;
            pd->duration = player::timeline_asset_duration(0, 0.0, 1.0);
            pd->wrap_mode = 0;
            pd->update_mode = 3;
            pd->scene_bindings = {
                {key_a->instance_id, anim_a->instance_id},
                {key_b->instance_id, anim_b->instance_id},
            };
            PlayableDirector::AnimationTrackState tr_a;
            tr_a.track_id = key_a->instance_id;
            tr_a.animator_id = anim_a->instance_id;
            PlayableDirector::AnimationClipState ca{};
            ca.start = 0.0;
            ca.end = 1.0;
            ca.clip_id = deact_clip->instance_id;
            tr_a.layers.push_back({ca});
            pd->animation_tracks.push_back(tr_a);

            PlayableDirector::AnimationTrackState tr_b;
            tr_b.track_id = key_b->instance_id;
            tr_b.animator_id = anim_b->instance_id;
            PlayableDirector::AnimationClipState cb{};
            cb.start = 0.0;
            cb.end = 1.0;
            cb.clip_id = walk->instance_id;
            tr_b.layers.push_back({cb});
            pd->animation_tracks.push_back(tr_b);

            struct ReentrantCtx {
                GameObject* target = nullptr;
                PlayableDirector* pd = nullptr;
                Object* key_b = nullptr;
                bool fired = false;
            };
            static ReentrantCtx s_reentrant;
            s_reentrant = {trigger, pd, key_b, false};
            add_game_object_activity_hook([](GameObject* go) {
                if (s_reentrant.target && go == s_reentrant.target && !go->active_self() && !s_reentrant.fired) {
                    s_reentrant.fired = true;
                    player::director_set_generic_binding(s_reentrant.pd, s_reentrant.key_b, nullptr);
                }
            });

            player::director_play(pd);
            player::director_set_time(pd, 0.5);
            player::director_evaluate(pd);
            s_reentrant.target = nullptr;
            expect(s_reentrant.fired && pd->animation_tracks[1].animator_id == 0 && released(anim_b) &&
                       near(x_of(anim_b), 5.0),
                   "reentrant: unbinding Track B inside Track A callback skips stale pose and does not strand B");
            player::director_stop(pd);
            expect(released(anim_a) && released(anim_b),
                   "reentrant: Stop leaves both A and B cleanly released");

            // Shared-Animator reentrant detach: Track A (m_IsActive=0 on Trigger) and Track B (Art.x=0.5)
            // share the SAME Animator; detaching Track B and scripting Art.x=9 inside Track A's callback
            // must stop the in-flight write loop from overwriting Art back to 0.5.
            AnimationClip* art_half = make_const_pos_clip("SharedReentrantArt", "Art", 0.5f, 1.0f);
            GameObject* owner_s = make_go("SharedReentrantOwner");
            Animator* shared_a = actor("SharedReentrantA");
            GameObject* trig_s = make_go("Trigger", true);
            trig_s->add_component(new Animator());
            trig_s->transform()->set_parent(shared_a->game_object->transform(), false);
            GameObject* art_s = make_go("Art");
            art_s->transform()->set_parent(shared_a->game_object->transform(), false);
            art_s->transform()->set_local_position({0.0f, 0.0f, 0.0f});

            auto* key_sa = new Object(ClassID::MonoBehaviour);
            auto* key_sb = new Object(ClassID::MonoBehaviour);
            auto* pd_s = new PlayableDirector();
            owner_s->add_component(pd_s);
            pd_s->tracks_parsed = true;
            pd_s->duration = player::timeline_asset_duration(0, 0.0, 1.0);
            pd_s->wrap_mode = 0;
            pd_s->update_mode = 3;
            pd_s->scene_bindings = {
                {key_sa->instance_id, shared_a->instance_id},
                {key_sb->instance_id, shared_a->instance_id},
            };
            PlayableDirector::AnimationTrackState tr_sa;
            tr_sa.track_id = key_sa->instance_id;
            tr_sa.animator_id = shared_a->instance_id;
            PlayableDirector::AnimationClipState csa{};
            csa.start = 0.0;
            csa.end = 1.0;
            csa.clip_id = deact_clip->instance_id;
            tr_sa.layers.push_back({csa});
            pd_s->animation_tracks.push_back(tr_sa);

            PlayableDirector::AnimationTrackState tr_sb;
            tr_sb.track_id = key_sb->instance_id;
            tr_sb.animator_id = shared_a->instance_id;
            PlayableDirector::AnimationClipState csb{};
            csb.start = 0.0;
            csb.end = 1.0;
            csb.clip_id = art_half->instance_id;
            tr_sb.layers.push_back({csb});
            pd_s->animation_tracks.push_back(tr_sb);

            struct SharedReentrantCtx {
                GameObject* target = nullptr;
                GameObject* art = nullptr;
                PlayableDirector* pd = nullptr;
                Object* key_b = nullptr;
                bool fired = false;
            };
            static SharedReentrantCtx s_shared_reentrant;
            s_shared_reentrant = {trig_s, art_s, pd_s, key_sb, false};
            add_game_object_activity_hook([](GameObject* go) {
                if (s_shared_reentrant.target && go == s_shared_reentrant.target && !go->active_self() &&
                    !s_shared_reentrant.fired) {
                    s_shared_reentrant.fired = true;
                    player::director_set_generic_binding(s_shared_reentrant.pd, s_shared_reentrant.key_b, nullptr);
                    s_shared_reentrant.art->transform()->set_local_position({9.0f, 0.0f, 0.0f});
                }
            });

            player::director_play(pd_s);
            player::director_set_time(pd_s, 0.5);
            player::director_evaluate(pd_s);
            s_shared_reentrant.target = nullptr;
            expect(s_shared_reentrant.fired && near(art_s->transform()->local_position.x, 9.0),
                   "reentrant-shared: detaching Track B on shared Animator skips in-flight Art write (stays 9)");

            player::director_advance(pd_s, 0.1);
            animate();
            expect(near(art_s->transform()->local_position.x, 9.0),
                   "reentrant-shared: Art stays 9 on subsequent frames after DeferredPruneGuard compaction");
            player::director_stop(pd_s);

            // Shared-property reentrant detach: Track A (m_IsActive=0 on Trigger), Track B (Art.x=0.25),
            // and upper Track C (Art.x=0.5) all share the SAME Animator. When Track A's callback detaches
            // upper Track C mid-apply_layered_pose(), Art must receive surviving Track B's 0.25 (NOT C's 0.5).
            AnimationClip* art_quarter = make_const_pos_clip("SharedPropArt025", "Art", 0.25f, 1.0f);
            GameObject* owner_sp = make_go("SharedPropOwner");
            Animator* shared_sp = actor("SharedPropA");
            GameObject* trig_sp = make_go("Trigger", true);
            trig_sp->add_component(new Animator());
            trig_sp->transform()->set_parent(shared_sp->game_object->transform(), false);
            GameObject* art_sp = make_go("Art");
            art_sp->transform()->set_parent(shared_sp->game_object->transform(), false);
            art_sp->transform()->set_local_position({0.0f, 0.0f, 0.0f});

            auto* key_sp0 = new Object(ClassID::MonoBehaviour);
            auto* key_sp1 = new Object(ClassID::MonoBehaviour);
            auto* key_sp2 = new Object(ClassID::MonoBehaviour);
            auto* pd_sp = new PlayableDirector();
            owner_sp->add_component(pd_sp);
            pd_sp->tracks_parsed = true;
            pd_sp->duration = player::timeline_asset_duration(0, 0.0, 1.0);
            pd_sp->wrap_mode = 0;
            pd_sp->update_mode = 3;
            pd_sp->scene_bindings = {
                {key_sp0->instance_id, shared_sp->instance_id},
                {key_sp1->instance_id, shared_sp->instance_id},
                {key_sp2->instance_id, shared_sp->instance_id},
            };
            PlayableDirector::AnimationTrackState tr_sp0;
            tr_sp0.track_id = key_sp0->instance_id;
            tr_sp0.animator_id = shared_sp->instance_id;
            PlayableDirector::AnimationClipState csp0{};
            csp0.start = 0.0;
            csp0.end = 1.0;
            csp0.clip_id = deact_clip->instance_id;
            tr_sp0.layers.push_back({csp0});
            pd_sp->animation_tracks.push_back(tr_sp0);

            PlayableDirector::AnimationTrackState tr_sp1;
            tr_sp1.track_id = key_sp1->instance_id;
            tr_sp1.animator_id = shared_sp->instance_id;
            PlayableDirector::AnimationClipState csp1{};
            csp1.start = 0.0;
            csp1.end = 1.0;
            csp1.clip_id = art_quarter->instance_id;
            tr_sp1.layers.push_back({csp1});
            pd_sp->animation_tracks.push_back(tr_sp1);

            PlayableDirector::AnimationTrackState tr_sp2;
            tr_sp2.track_id = key_sp2->instance_id;
            tr_sp2.animator_id = shared_sp->instance_id;
            PlayableDirector::AnimationClipState csp2{};
            csp2.start = 0.0;
            csp2.end = 1.0;
            csp2.clip_id = art_half->instance_id;
            tr_sp2.layers.push_back({csp2});
            pd_sp->animation_tracks.push_back(tr_sp2);

            struct SharedPropCtx {
                GameObject* target = nullptr;
                PlayableDirector* pd = nullptr;
                Object* key_upper = nullptr;
                bool fired = false;
            };
            static SharedPropCtx s_shared_prop;
            s_shared_prop = {trig_sp, pd_sp, key_sp2, false};
            add_game_object_activity_hook([](GameObject* go) {
                if (s_shared_prop.target && go == s_shared_prop.target && !go->active_self() && !s_shared_prop.fired) {
                    s_shared_prop.fired = true;
                    player::director_set_generic_binding(s_shared_prop.pd, s_shared_prop.key_upper, nullptr);
                }
            });

            player::director_play(pd_sp);
            player::director_set_time(pd_sp, 0.5);
            player::director_evaluate(pd_sp);
            s_shared_prop.target = nullptr;
            expect(s_shared_prop.fired && near(art_sp->transform()->local_position.x, 0.25),
                   "reentrant-shared-prop: detaching upper Track C mid-eval reblends Art to surviving Track B (0.25)");
            player::director_stop(pd_sp);
        }

        // 11d. Deferred ClearGenericBinding must be flushed when the director's GameObject is deactivated,
        //      so ClearGenericBinding -> SetActive(false) -> SetActive(true) -> Play() does not drive the cleared track.
        {
            GameObject* owner = make_go("DeactClearOwner");
            Animator* a = actor("DeactClearActor");
            auto* key = new Object(ClassID::MonoBehaviour);
            auto* pd = new PlayableDirector();
            owner->add_component(pd);
            pd->tracks_parsed = true;
            pd->duration = player::timeline_asset_duration(0, 0.0, 2.0);
            pd->wrap_mode = 0;
            pd->update_mode = 3;
            pd->scene_bindings = {{key->instance_id, a->instance_id}};
            PlayableDirector::AnimationTrackState tr;
            tr.track_id = key->instance_id;
            tr.animator_id = a->instance_id;
            PlayableDirector::AnimationClipState c{};
            c.start = 0.0;
            c.end = 2.0;
            c.clip_id = walk->instance_id;
            tr.layers.push_back({c});
            pd->animation_tracks.push_back(tr);

            player::director_play(pd);
            player::director_advance(pd, 0.5);
            animate();
            expect(near(x_of(a), 0.5), "deact-clear: initial Play drives actor to 0.5");

            player::director_clear_generic_binding(pd, key);
            expect(pd->bindings_stale_on_stop && !released(a),
                   "deact-clear: ClearGenericBinding defers while graph_active");

            player::set_active(owner, false);
            expect(!pd->graph_active && !pd->bindings_stale_on_stop && pd->animation_tracks[0].animator_id == 0 &&
                       released(a),
                   "deact-clear: deactivating director flushes deferred ClearGenericBinding and releases actor");

            a->game_object->transform()->set_local_position({7.0f, 0.0f, 0.0f});
            player::set_active(owner, true);
            player::director_play(pd);
            player::director_advance(pd, 0.5);
            animate();
            expect(released(a) && near(x_of(a), 7.0),
                   "deact-clear: reactivating and calling Play() does not drive the cleared Animator");
            player::director_stop(pd);
        }

        // 11e. release_timeline called reentrantly while controller evaluate() is running (e.g. an AnimationEvent
        //      calling Play -> Evaluate -> Stop) must still refresh defaults (keep=false) / preserve defaults
        //      (keep=true) and invalidate write caches once evaluation exits.
        for (int keep = 0; keep < 2; keep++) {
            AnimationClip* idle_art10 = make_const_pos_clip("EvalRelIdleArt10", "Art", 10.0f);
            AnimationClip* tl_art2 = make_const_pos_clip("EvalRelTlArt2", "Art", 2.0f);

            auto ev_data = std::make_shared<anim::ClipData>();
            ev_data->start = 0.0f;
            ev_data->stop = 1.0f;
            anim::Event ev;
            ev.time = 0.05f;
            ev.function = "TriggerTimeline";
            ev_data->events.push_back(ev);
            auto* ev_clip = new AnimationClip();
            ev_clip->name = "EvalRelEvent";
            ev_clip->length = 1.0f;
            ev_clip->data = std::move(ev_data);

            anim::State s0;
            s0.name_hash = anim::crc32(std::string("EventState"));
            s0.full_path_hash = anim::crc32(std::string("Base Layer.EventState"));
            s0.write_defaults = true;
            s0.blend_tree_index = {0};
            anim::BlendTree t0;
            anim::BlendNode l0;
            l0.clip_index = 0;
            t0.nodes.push_back(l0);
            s0.blend_trees.push_back(t0);

            anim::State s1;
            s1.name_hash = anim::crc32(std::string("Idle"));
            s1.full_path_hash = anim::crc32(std::string("Base Layer.Idle"));
            s1.write_defaults = true;
            s1.blend_tree_index = {0};
            anim::BlendTree t1;
            anim::BlendNode l1;
            l1.clip_index = 1;
            t1.nodes.push_back(l1);
            s1.blend_trees.push_back(t1);

            anim::StateMachine sm;
            sm.states = {s0, s1};
            auto* ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
            ctrl->clips = {ev_clip, idle_art10};
            auto cd = std::make_shared<anim::ControllerData>();
            cd->state_machines = {sm};
            cd->layers = {anim::Layer{}};
            ctrl->data = std::move(cd);

            GameObject* go = make_go(keep ? "EvalRelKeep" : "EvalRelEnabled");
            GameObject* art = make_go("Art");
            art->transform()->set_parent(go->transform(), false);
            art->transform()->set_local_position({0.0f, 0.0f, 0.0f});
            auto* a = new Animator();
            a->controller = ctrl;
            a->keep_state_on_disable = (keep != 0);
            go->add_component(a);
            a->ensure_initialized();

            PlayableDirector* pd = director(1.0, make_go("EvalRelDir"), nullptr, 0, 0, 0, a, tl_art2);

            struct EvalRelCtx {
                GameObject* go = nullptr;
                PlayableDirector* pd = nullptr;
                bool fired = false;
            };
            static EvalRelCtx s_eval_rel;
            s_eval_rel = {go, pd, false};
            anim::set_event_observer_for_test([](GameObject* target, const anim::Event&) {
                if (target == s_eval_rel.go && !s_eval_rel.fired) {
                    s_eval_rel.fired = true;
                    player::director_play(s_eval_rel.pd);
                    player::director_evaluate(s_eval_rel.pd);
                    player::director_stop(s_eval_rel.pd);
                }
            });

            // First tick binds Art default=0 (t=0.02); second and third ticks cross t=0.05 event during evaluate().
            anim::update(0.02f, 0.02f, 1.0f);
            anim::update(0.02f, 0.02f, 1.0f);
            anim::update(0.02f, 0.02f, 1.0f);
            anim::set_event_observer_for_test(nullptr);
            const bool fired_and_posed = s_eval_rel.fired && near(art->transform()->local_position.x, 2.0f);

            // Next controller update: keep=false must retain Art=2; keep=true must write original default Art=0.
            anim::update(0.02f, 0.02f, 1.0f);
            expect(fired_and_posed && near(art->transform()->local_position.x, keep ? 0.0f : 2.0f),
                   keep ? "eval-release (keep=true): release during evaluate() clears write cache and restores Art=0"
                        : "eval-release (keep=false): release during evaluate() refreshes defaults and retains Art=2");

            player::set_active(go, false);
            anim::update(0.02f, 0.02f, 1.0f);
        }

        // 11f. Changing controller presence on the same Animator + RebindPlayableGraphOutputs() must recompute
        //      Auto track root offsets (has_controller false -> true -> false).
        {
            GameObject* owner = make_go("SameAnimCtrlOwner");
            Animator* a = actor("SameAnimCtrlActor");
            a->game_object->transform()->set_local_position({0.0f, 0.0f, 0.0f});
            auto* key = new Object(ClassID::MonoBehaviour);
            auto* pd = new PlayableDirector();
            owner->add_component(pd);
            pd->tracks_parsed = true;
            pd->duration = player::timeline_asset_duration(0, 0.0, 2.0);
            pd->wrap_mode = 0;
            pd->update_mode = 3;
            pd->scene_bindings = {{key->instance_id, a->instance_id}};

            PlayableDirector::AnimationTrackState tr;
            tr.track_id = key->instance_id;
            tr.animator_id = a->instance_id;
            tr.parsed_has_controller = false;
            tr.has_offset_source = true;
            tr.track_offset = 2;  // Auto
            tr.track_offset_pos = {10.0f, 0.0f, 0.0f};
            PlayableDirector::AnimationClipState c{};
            c.start = 0.0;
            c.end = 2.0;
            c.clip_id = walk->instance_id;
            anim::TrackOffsetSource src;
            src.track_offset = 2;
            src.has_controller = false;
            src.position = {10.0f, 0.0f, 0.0f};
            c.root_offset = anim::timeline_root_offset(src, {0, 0, 0}, {0, 0, 0}, c.offset_pos, c.offset_rot);
            tr.layers.push_back({c});
            pd->animation_tracks.push_back(tr);

            player::director_play(pd);
            player::director_advance(pd, 1.0);
            animate();
            expect(near(x_of(a), 11.0), "same-anim-ctrl: without controller, Auto applies +10 track offset (11.0)");

            // Assign controller on the SAME Animator and call RebindPlayableGraphOutputs():
            // position-only Auto track must disable +10 offset AND retire the synthetic root rotation slot
            // so scripted rotation (z=1) is no longer overwritten back to identity.
            a->controller = idle_controller();
            player::director_rebind_outputs(pd);
            a->game_object->transform()->set_local_rotation({0.0f, 0.0f, 1.0f, 0.0f});
            player::director_advance(pd, 0.5);  // t = 1.5
            animate();
            expect(near(x_of(a), 1.5) && near(a->game_object->transform()->local_rotation.z, 1.0),
                   "same-anim-ctrl: adding controller + RebindPlayableGraphOutputs disables Auto offset (1.5) and retires synthetic root rotation slot (z=1)");

            // Remove controller on the SAME Animator and call RebindPlayableGraphOutputs().
            a->controller = nullptr;
            player::director_rebind_outputs(pd);
            player::director_advance(pd, 0.5);  // t = 2.0
            animate();
            expect(near(x_of(a), 12.0),
                   "same-anim-ctrl: removing controller + RebindPlayableGraphOutputs restores Auto offset (12.0)");
            player::director_stop(pd);
        }

        // 11g. Unsampled surviving clips must match by canonical resolved component slot identity, not
        //      (GameObject, attribute, custom_type): detaching a SpriteRenderer.m_Enabled track while an
        //      unsampled future clip targets Animator.m_Enabled on the same GameObject must retire SpriteRenderer.
        {
            auto make_enabled_clip = [](const char* name, int32_t type_id) {
                auto data = std::make_shared<anim::ClipData>();
                anim::Binding b;
                b.path = anim::crc32(std::string("Target"));
                b.attribute = anim::crc32(std::string("m_Enabled"));
                b.type_id = type_id;
                b.curves = 1;
                b.first_curve = 0;
                data->bindings.push_back(b);
                add_curve(*data, {{0.0f, 0.0f}, {1.0f, 0.0f}});
                data->start = 0.0f;
                data->stop = 1.0f;
                auto* clip = new AnimationClip();
                clip->name = name;
                clip->length = 1.0f;
                clip->data = std::move(data);
                return clip;
            };
            AnimationClip* sr_clip = make_enabled_clip("SrDisable", int32_t(ClassID::SpriteRenderer));
            AnimationClip* anim_clip = make_enabled_clip("AnimDisable", int32_t(ClassID::Animator));

            GameObject* owner = make_go("CompDisambigOwner");
            Animator* a = actor("CompDisambigActor");
            GameObject* target = make_go("Target");
            target->transform()->set_parent(a->game_object->transform(), false);
            auto* sr = new render::SpriteRenderer();
            sr->enabled = true;
            target->add_component(sr);
            auto* child_anim = new Animator();
            child_anim->enabled = true;
            target->add_component(child_anim);

            auto* key_sr = new Object(ClassID::MonoBehaviour);
            auto* key_an = new Object(ClassID::MonoBehaviour);
            auto* pd = new PlayableDirector();
            owner->add_component(pd);
            pd->tracks_parsed = true;
            pd->duration = player::timeline_asset_duration(0, 0.0, 1.0);
            pd->wrap_mode = 0;
            pd->update_mode = 3;
            pd->scene_bindings = {
                {key_sr->instance_id, a->instance_id},
                {key_an->instance_id, a->instance_id},
            };
            PlayableDirector::AnimationTrackState tr_sr;
            tr_sr.track_id = key_sr->instance_id;
            tr_sr.animator_id = a->instance_id;
            PlayableDirector::AnimationClipState csr{};
            csr.start = 0.0;
            csr.end = 1.0;
            csr.clip_id = sr_clip->instance_id;
            tr_sr.layers.push_back({csr});
            pd->animation_tracks.push_back(tr_sr);

            PlayableDirector::AnimationTrackState tr_an;
            tr_an.track_id = key_an->instance_id;
            tr_an.animator_id = a->instance_id;
            PlayableDirector::AnimationClipState can{};
            can.start = 0.5;
            can.end = 1.0;
            can.clip_id = anim_clip->instance_id;
            tr_an.layers.push_back({can});
            pd->animation_tracks.push_back(tr_an);

            // Evaluate at t=0: Track SR binds SpriteRenderer.enabled=false; Track AN clip at [0.5, 1.0] is unsampled.
            player::director_play(pd);
            animate();
            expect(!sr->enabled && child_anim->enabled,
                   "comp-disambig: Track SR disables SpriteRenderer at t=0 while future Track AN clip is unsampled");

            // Detach Track SR and re-enable SpriteRenderer: unsampled Track AN (Animator.m_Enabled) must NOT retain SR!
            player::director_set_generic_binding(pd, key_sr, nullptr);
            sr->enabled = true;
            player::director_advance(pd, 0.1);
            animate();
            expect(sr->enabled,
                   "comp-disambig: detaching SpriteRenderer track retires its slot despite unsampled Animator.m_Enabled clip");
            player::director_stop(pd);
        }

        // 11h. Pending samples survive detachment only for surviving tracks (not by clip_id alone):
        //      two tracks reuse the same AnimationClip with different start times; detaching Track 2
        //      between director_advance() and anim::update() must remove Track 2's pending sample.
        {
            GameObject* owner = make_go("SharedClipOwner");
            Animator* a = actor("SharedClipActor");
            auto* key1 = new Object(ClassID::MonoBehaviour);
            auto* key2 = new Object(ClassID::MonoBehaviour);
            auto* pd = new PlayableDirector();
            owner->add_component(pd);
            pd->tracks_parsed = true;
            pd->duration = player::timeline_asset_duration(0, 0.0, 2.5);
            pd->wrap_mode = 0;
            pd->update_mode = 3;
            pd->scene_bindings = {
                {key1->instance_id, a->instance_id},
                {key2->instance_id, a->instance_id},
            };
            PlayableDirector::AnimationTrackState tr1;
            tr1.track_id = key1->instance_id;
            tr1.animator_id = a->instance_id;
            PlayableDirector::AnimationClipState c1{};
            c1.start = 0.0;
            c1.end = 2.0;
            c1.clip_id = walk->instance_id;
            tr1.layers.push_back({c1});
            pd->animation_tracks.push_back(tr1);

            PlayableDirector::AnimationTrackState tr2;
            tr2.track_id = key2->instance_id;
            tr2.animator_id = a->instance_id;
            PlayableDirector::AnimationClipState c2{};
            c2.start = 0.25;
            c2.end = 2.25;
            c2.clip_id = walk->instance_id;
            tr2.layers.push_back({c2});
            pd->animation_tracks.push_back(tr2);

            player::director_play(pd);
            player::director_advance(pd, 0.5);  // queues pending layers: Track 1 at t=0.5, Track 2 at t=0.25
            player::director_set_generic_binding(pd, key2, nullptr);  // detach Track 2 before animate()
            animate();
            expect(near(x_of(a), 0.5),
                   "shared-clip-pending: detaching Track 2 before animate() drops its pending sample (x=0.5, not 0.25)");
            player::director_stop(pd);
        }

        // 11i. Queued pending samples must refresh per-track Auto root offsets (both enabling on controller
        //      removal and disabling on controller addition even when a sibling track reuses the same clip).
        {
            // (a) Removing controller between director_advance() and animate() enables queued Auto offset (+10).
            GameObject* owner_rm = make_go("QueuedOffRmOwner");
            Animator* a_rm = actor("QueuedOffRmActor");
            a_rm->controller = idle_controller();
            a_rm->game_object->transform()->set_local_position({0.0f, 0.0f, 0.0f});
            auto* key_rm = new Object(ClassID::MonoBehaviour);
            auto* pd_rm = new PlayableDirector();
            owner_rm->add_component(pd_rm);
            pd_rm->tracks_parsed = true;
            pd_rm->duration = player::timeline_asset_duration(0, 0.0, 3.0);
            pd_rm->wrap_mode = 0;
            pd_rm->update_mode = 3;
            pd_rm->scene_bindings = {{key_rm->instance_id, a_rm->instance_id}};

            PlayableDirector::AnimationTrackState tr_rm;
            tr_rm.track_id = key_rm->instance_id;
            tr_rm.animator_id = a_rm->instance_id;
            tr_rm.parsed_has_controller = true;
            tr_rm.has_offset_source = true;
            tr_rm.track_offset = 2;  // Auto
            tr_rm.track_offset_pos = {10.0f, 0.0f, 0.0f};
            PlayableDirector::AnimationClipState c_rm{};
            c_rm.start = 0.0;
            c_rm.end = 3.0;
            c_rm.clip_id = walk->instance_id;
            c_rm.root_offset = false;
            tr_rm.layers.push_back({c_rm});
            pd_rm->animation_tracks.push_back(tr_rm);

            player::director_play(pd_rm);
            player::director_advance(pd_rm, 2.0);  // queues pending sample with root_offset = false
            a_rm->controller = nullptr;
            player::director_rebind_outputs(pd_rm);  // before animate(): must enable queued root_offset = true (+10)
            animate();
            expect(near(x_of(a_rm), 12.0),
                   "queued-auto-offset: removing controller before animate() enables queued Auto offset (12.0)");
            player::director_stop(pd_rm);

            // (b) Adding controller between director_advance() and animate() disables Auto track's queued offset
            //     even when a sibling track reuses the exact same AnimationClip with ApplyTransformOffsets!
            GameObject* owner_sib = make_go("QueuedOffSibOwner");
            Animator* a_sib = actor("QueuedOffSibActor");
            a_sib->game_object->transform()->set_local_position({0.0f, 0.0f, 0.0f});
            auto* key_fixed = new Object(ClassID::MonoBehaviour);
            auto* key_auto = new Object(ClassID::MonoBehaviour);
            auto* pd_sib = new PlayableDirector();
            owner_sib->add_component(pd_sib);
            pd_sib->tracks_parsed = true;
            pd_sib->duration = player::timeline_asset_duration(0, 0.0, 2.0);
            pd_sib->wrap_mode = 0;
            pd_sib->update_mode = 3;
            pd_sib->scene_bindings = {
                {key_fixed->instance_id, a_sib->instance_id},
                {key_auto->instance_id, a_sib->instance_id},
            };

            PlayableDirector::AnimationTrackState tr_fixed;
            tr_fixed.track_id = key_fixed->instance_id;
            tr_fixed.animator_id = a_sib->instance_id;
            tr_fixed.parsed_has_controller = false;
            tr_fixed.has_offset_source = true;
            tr_fixed.track_offset = 0;  // ApplyTransformOffsets (always keeps root_offset = true)
            tr_fixed.track_offset_pos = {20.0f, 0.0f, 0.0f};
            PlayableDirector::AnimationClipState c_fixed{};
            c_fixed.start = 0.0;
            c_fixed.end = 0.5;
            c_fixed.clip_id = walk->instance_id;
            anim::TrackOffsetSource src_fixed;
            src_fixed.track_offset = 0;
            src_fixed.has_controller = false;
            src_fixed.position = {20.0f, 0.0f, 0.0f};
            c_fixed.root_offset =
                anim::timeline_root_offset(src_fixed, {0, 0, 0}, {0, 0, 0}, c_fixed.offset_pos, c_fixed.offset_rot);
            tr_fixed.layers.push_back({c_fixed});
            pd_sib->animation_tracks.push_back(tr_fixed);

            PlayableDirector::AnimationTrackState tr_auto;
            tr_auto.track_id = key_auto->instance_id;
            tr_auto.animator_id = a_sib->instance_id;
            tr_auto.parsed_has_controller = false;
            tr_auto.has_offset_source = true;
            tr_auto.track_offset = 2;  // Auto
            tr_auto.track_offset_pos = {10.0f, 0.0f, 0.0f};
            PlayableDirector::AnimationClipState c_auto{};
            c_auto.start = 0.0;
            c_auto.end = 2.0;
            c_auto.clip_id = walk->instance_id;
            anim::TrackOffsetSource src_auto;
            src_auto.track_offset = 2;
            src_auto.has_controller = false;
            src_auto.position = {10.0f, 0.0f, 0.0f};
            c_auto.root_offset =
                anim::timeline_root_offset(src_auto, {0, 0, 0}, {0, 0, 0}, c_auto.offset_pos, c_auto.offset_rot);
            tr_auto.layers.push_back({c_auto});
            pd_sib->animation_tracks.push_back(tr_auto);

            player::director_play(pd_sib);
            player::director_advance(pd_sib, 1.5);  // queues tr_auto sample (walk @ 1.5, root_offset=true)
            a_sib->controller = idle_controller();
            player::director_rebind_outputs(pd_sib);  // disables tr_auto's queued offset despite tr_fixed reusing walk
            animate();
            expect(near(x_of(a_sib), 1.5),
                   "queued-auto-offset: adding controller disables Auto track's queued offset despite sibling reusing clip (1.5)");
            player::director_stop(pd_sib);
        }

        // 11j. Unsampled surviving offset clip must preserve canonical root position rest default when a
        //      non-offset position-only track is detached before the rotation-only offset clip first samples.
        {
            AnimationClip* pos_clip = make_const_pos_clip("RootPos105", "", 10.5f, 1.0f);
            auto rot_data = std::make_shared<anim::ClipData>();
            anim::Binding rb;
            rb.path = 0;
            rb.attribute = 2;  // Transform m_LocalRotation (kTransformRotation)
            rb.type_id = 4;
            rb.curves = 4;
            rb.first_curve = 0;
            rot_data->bindings.push_back(rb);
            add_curve(*rot_data, {{0.0f, 0.0f}, {1.0f, 0.0f}});
            add_curve(*rot_data, {{0.0f, 0.0f}, {1.0f, 0.0f}});
            add_curve(*rot_data, {{0.0f, 0.0f}, {1.0f, 0.0f}});
            add_curve(*rot_data, {{0.0f, 1.0f}, {1.0f, 1.0f}});
            rot_data->start = 0.0f;
            rot_data->stop = 1.0f;
            auto* rot_clip = new AnimationClip();
            rot_clip->name = "RootRotOnly";
            rot_clip->length = 1.0f;
            rot_clip->data = std::move(rot_data);

            GameObject* owner = make_go("UnsampledRootRestOwner");
            Animator* a = actor("UnsampledRootRestActor");
            a->game_object->transform()->set_local_position({15.0f, 0.0f, 0.0f});
            auto* key_pos = new Object(ClassID::MonoBehaviour);
            auto* key_rot = new Object(ClassID::MonoBehaviour);
            auto* pd = new PlayableDirector();
            owner->add_component(pd);
            pd->tracks_parsed = true;
            pd->duration = player::timeline_asset_duration(0, 0.0, 1.0);
            pd->wrap_mode = 0;
            pd->update_mode = 3;
            pd->scene_bindings = {
                {key_pos->instance_id, a->instance_id},
                {key_rot->instance_id, a->instance_id},
            };

            PlayableDirector::AnimationTrackState tr_pos;
            tr_pos.track_id = key_pos->instance_id;
            tr_pos.animator_id = a->instance_id;
            PlayableDirector::AnimationClipState cp{};
            cp.start = 0.0;
            cp.end = 1.0;
            cp.clip_id = pos_clip->instance_id;
            cp.root_offset = false;
            tr_pos.layers.push_back({cp});
            pd->animation_tracks.push_back(tr_pos);

            PlayableDirector::AnimationTrackState tr_rot;
            tr_rot.track_id = key_rot->instance_id;
            tr_rot.animator_id = a->instance_id;
            tr_rot.has_offset_source = true;
            tr_rot.track_offset = 0;  // ApplyTransformOffsets
            PlayableDirector::AnimationClipState cr{};
            cr.start = 0.5;
            cr.end = 1.0;
            cr.clip_id = rot_clip->instance_id;
            cr.root_offset = true;
            cr.offset_pos = {0.0f, 0.0f, 0.0f};
            cr.offset_rot = {0.0f, 0.0f, 0.0f, 1.0f};
            tr_rot.layers.push_back({cr});
            pd->animation_tracks.push_back(tr_rot);

            // At t=0: tr_pos drives root x from 15.0 to 10.5; tr_rot (at [0.5, 1.0]) is unsampled so root_pos_slot==-2.
            player::director_play(pd);
            animate();
            expect(near(x_of(a), 10.5),
                   "unsampled-root-rest: non-offset Track 1 drives root x to 10.5 while Track 2 is unsampled");

            // Detach Track 1 before Track 2 first samples; advancing to t=0.6 must use original rest default 15.0!
            player::director_set_generic_binding(pd, key_pos, nullptr);
            player::director_advance(pd, 0.6);
            animate();
            expect(near(x_of(a), 15.0),
                   "unsampled-root-rest: unsampled rotation-only offset clip preserves original root position rest default (15.0)");
            player::director_stop(pd);
        }
    }

    // 12. AnimationTrack root-position localScale scaling under Animator.applyRootMotion.
    {
        auto pos_near = [](const Vector3& a, float x, float y, float z) {
            return near(a.x, x) && near(a.y, y) && near(a.z, z);
        };
        auto make_root_pos_clip = [](const char* name, float len, const std::vector<std::pair<float, float>>& kx,
                                     const std::vector<std::pair<float, float>>& ky,
                                     const std::vector<std::pair<float, float>>& kz) {
            auto d = std::make_shared<anim::ClipData>();
            anim::Binding b;
            b.path = 0;
            b.attribute = anim::kTransformPosition;
            b.type_id = 4;
            b.curves = 3;
            b.first_curve = 0;
            d->bindings.push_back(b);
            add_curve(*d, kx);
            add_curve(*d, ky);
            add_curve(*d, kz);
            d->has_root_curve = true;
            d->root_binding = 0;
            d->start = 0.0f;
            d->stop = len;
            auto* c = new AnimationClip();
            c->name = name;
            c->length = len;
            c->data = std::move(d);
            return c;
        };
        auto apply_offset = [](PlayableDirector::AnimationClipState& c, const anim::TrackOffsetSource& src,
                               const Vector3& clip_pos, const Vector3& clip_euler, bool remove_start = false) {
            c.root_offset = anim::timeline_root_offset(src, clip_pos, clip_euler, c.offset_pos, c.offset_rot);
            c.remove_start = remove_start;
        };

        // 12a. apply_root_motion = true with local_scale = (-1, 1, 1): remove_start = false, remove_start = true,
        //      unscaled offset_pos, and offset_rot applied after local_scale.
        {
            AnimationClip* diag = make_root_pos_clip("RootDiag", 2.0f, {{0.0f, 0.0f}, {2.0f, 2.64f}},
                                                     {{0.0f, 0.0f}, {2.0f, -1.88f}}, {{0.0f, 0.0f}});
            GameObject* o = make_go("scale-rm-false-rso");
            Animator* a = actor("scale-rm-actor", 0, true);
            a->game_object->transform()->set_local_position({0.0f, 0.0f, 0.0f});
            a->game_object->transform()->local_scale = {-1.0f, 1.0f, 1.0f};
            PlayableDirector* d = director(2.0, o, nullptr, 0, 0, 0, a, diag);
            anim::TrackOffsetSource src;
            src.track_offset = 0;  // ApplyTransformOffsets
            apply_offset(d->animation_tracks[0].layers[0][0], src, {10.0f, 5.0f, 0.0f}, {0, 0, 0}, false);
            player::director_play(d);
            player::director_advance(d, 2.0);
            animate();
            expect(pos_near(a->game_object->transform()->local_position, 7.36f, 3.12f, 0.0f),
                   "root-scale rm=true rso=false: flips root_pos.x (-2.64) while leaving offset_pos (10, 5) unscaled");
            player::director_stop(d);

            // remove_start = true: relative displacement (3, 3, 0) scales by (-1, 1, 1) -> (-3, 3, 0), offset unscaled.
            AnimationClip* shifted = make_root_pos_clip("RootShifted", 1.0f, {{0.0f, 1.0f}, {1.0f, 4.0f}},
                                                        {{0.0f, 2.0f}, {1.0f, 5.0f}}, {{0.0f, 0.0f}});
            GameObject* o2 = make_go("scale-rm-true-rso");
            Animator* a2 = actor("scale-rm-rso-actor", 0, true);
            a2->game_object->transform()->set_local_position({0.0f, 0.0f, 0.0f});
            a2->game_object->transform()->local_scale = {-1.0f, 1.0f, 1.0f};
            PlayableDirector* d2 = director(1.0, o2, nullptr, 0, 0, 0, a2, shifted);
            apply_offset(d2->animation_tracks[0].layers[0][0], src, {-2.59f, -1.89f, 0.0f}, {0, 0, 0}, true);
            player::director_play(d2);
            animate();
            const bool at_start = pos_near(a2->game_object->transform()->local_position, -2.59f, -1.89f, 0.0f);
            player::director_advance(d2, 1.0);
            animate();
            expect(at_start && pos_near(a2->game_object->transform()->local_position, -5.59f, 1.11f, 0.0f),
                   "root-scale rm=true rso=true: scales relative displacement by (-1, 1, 1) with unscaled offset_pos");
            player::director_stop(d2);

            // offset_rot applied after local_scale: walk(1)=(1,0,0) -> scale(-1,1,1)=(-1,0,0) -> rotZ(90)=(0,-1,0) + (10,0,0).
            GameObject* o3 = make_go("scale-rm-rot");
            Animator* a3 = actor("scale-rm-rot-actor", 0, true);
            a3->game_object->transform()->local_scale = {-1.0f, 1.0f, 1.0f};
            PlayableDirector* d3 = director(2.0, o3, nullptr, 0, 0, 0, a3, walk);
            anim::TrackOffsetSource rot_src;
            rot_src.track_offset = 0;
            rot_src.position = {10.0f, 0.0f, 0.0f};
            rot_src.euler = {0.0f, 0.0f, 90.0f};
            apply_offset(d3->animation_tracks[0].layers[0][0], rot_src, {0, 0, 0}, {0, 0, 0}, false);
            player::director_play(d3);
            player::director_advance(d3, 1.0);
            animate();
            expect(pos_near(a3->game_object->transform()->local_position, 10.0f, -1.0f, 0.0f),
                   "root-scale rm=true: local_scale applies before offset_rot (Z 90 deg) and offset_pos");
            player::director_stop(d3);
        }

        // 12b. apply_root_motion = true with local_scale = (-2, 2, 2) and infinite clip + infinite offset position.
        {
            AnimationClip* inf_clip = make_root_pos_clip("RootInfinite", 1.0f, {{0.0f, 0.0f}, {1.0f, 1.0f}},
                                                         {{0.0f, -0.345f}, {1.0f, 0.0f}}, {{0.0f, 0.0f}});
            GameObject* o = make_go("scale-rm-infinite");
            Animator* a = actor("scale-rm-infinite-actor", 0, true);
            a->game_object->transform()->set_local_position({2.74f, -5.46f, 0.0f});
            a->game_object->transform()->local_scale = {-2.0f, 2.0f, 2.0f};
            PlayableDirector* d = director(1.0, o, nullptr, 0, 0, 0, a, inf_clip);
            auto& c = d->animation_tracks[0].layers[0][0];
            c.infinite = true;
            c.pre_time = c.post_time = std::numeric_limits<double>::infinity();
            anim::TrackOffsetSource src;
            src.track_offset = 0;
            apply_offset(c, src, {2.74f, -4.77f, 0.0f}, {0, 0, 0}, false);
            player::director_play(d);
            animate();
            const bool t0_ok = pos_near(a->game_object->transform()->local_position, 2.74f, -5.46f, 0.0f);
            player::director_advance(d, 1.0);
            animate();
            const bool t1_ok = pos_near(a->game_object->transform()->local_position, 0.74f, -4.77f, 0.0f);
            expect(t0_ok && t1_ok,
                   "root-scale rm=true infinite: scales curve by (-2, 2, 2) while leaving infinite offset_pos unscaled");
            player::director_stop(d);
        }

        // 12c. apply_root_motion = true with unkeyed root position (rotation-only clip): rest_p must NOT be scaled.
        {
            auto rot_data = std::make_shared<anim::ClipData>();
            anim::Binding rb;
            rb.path = 0;
            rb.attribute = anim::kTransformEuler;
            rb.type_id = 4;
            rb.curves = 3;
            rb.first_curve = 0;
            rot_data->bindings.push_back(rb);
            add_curve(*rot_data, {{0.0f, 0.0f}});
            add_curve(*rot_data, {{0.0f, 0.0f}});
            add_curve(*rot_data, {{0.0f, 45.0f}});
            rot_data->start = 0.0f;
            rot_data->stop = 1.0f;
            auto* rot_only = new AnimationClip();
            rot_only->name = "RootRotOnlyScale";
            rot_only->length = 1.0f;
            rot_only->data = std::move(rot_data);

            GameObject* o = make_go("scale-rm-unkeyed-pos");
            Animator* a = actor("scale-rm-unkeyed-actor", 0, true);
            a->game_object->transform()->set_local_position({2.0f, 3.0f, 0.0f});
            a->game_object->transform()->local_scale = {-2.0f, 3.0f, 1.0f};
            PlayableDirector* d = director(1.0, o, nullptr, 0, 0, 0, a, rot_only);
            anim::TrackOffsetSource src;
            src.track_offset = 0;
            src.position = {0.0f, 10.0f, 0.0f};
            apply_offset(d->animation_tracks[0].layers[0][0], src, {0, 0, 0}, {0, 0, 0}, false);
            player::director_play(d);
            player::director_advance(d, 0.5);
            animate();
            expect(pos_near(a->game_object->transform()->local_position, 2.0f, 13.0f, 0.0f),
                   "root-scale rm=true unkeyed root position: rest_p is not scaled by local_scale");
            player::director_stop(d);
        }

        // 12d. apply_root_motion = false with non-unit local_scale (both with controller and without):
        //      root_pos must NOT be scaled.
        {
            GameObject* o1 = make_go("scale-no-rm-ctrl");
            Animator* a1 = actor("scale-no-rm-ctrl-actor", 0, false);
            a1->controller = idle_controller();
            a1->runtime.reset();
            a1->ensure_initialized();
            a1->game_object->transform()->local_scale = {-1.0f, 1.0f, 1.0f};
            PlayableDirector* d1 = director(2.0, o1, nullptr, 0, 0, 0, a1, walk);
            anim::TrackOffsetSource src1;
            src1.track_offset = 0;  // ApplyTransformOffsets
            src1.has_controller = true;
            apply_offset(d1->animation_tracks[0].layers[0][0], src1, {1.0f, 2.0f, 0.0f}, {0, 0, 0}, false);
            player::director_play(d1);
            player::director_advance(d1, 1.5);
            animate();
            expect(pos_near(a1->game_object->transform()->local_position, 2.5f, 2.0f, 0.0f),
                   "root-scale rm=false has_controller=true: (-1, 1, 1) does not scale root_pos");
            player::director_stop(d1);

            AnimationClip* small_clip = make_root_pos_clip("RootSmallScale", 1.0f, {{0.0f, 0.5f}}, {{0.0f, -0.3f}},
                                                           {{0.0f, 0.0f}});
            GameObject* o2 = make_go("scale-no-rm-small");
            Animator* a2 = actor("scale-no-rm-small-actor", 0, false);
            a2->game_object->transform()->local_scale = {0.048f, 0.145f, 0.145f};
            PlayableDirector* d2 = director(1.0, o2, nullptr, 0, 0, 0, a2, small_clip);
            auto& c2 = d2->animation_tracks[0].layers[0][0];
            c2.infinite = true;
            c2.pre_time = c2.post_time = std::numeric_limits<double>::infinity();
            anim::TrackOffsetSource src2;
            src2.track_offset = 0;
            apply_offset(c2, src2, {0.192f, 1.557f, 0.0f}, {0, 0, 0}, false);
            player::director_play(d2);
            animate();
            expect(pos_near(a2->game_object->transform()->local_position, 0.692f, 1.257f, 0.0f),
                   "root-scale rm=false: (0.048, 0.145, 0.145) does not scale root_pos");
            player::director_stop(d2);
        }

        // 12e. Overlapping 2-clip blend on an AnimationTrack with apply_root_motion = true and local_scale = (-1, 1, 1).
        {
            AnimationClip* clip_a = make_root_pos_clip("BlendRootA", 2.0f, {{0.0f, 2.0f}}, {{0.0f, 0.0f}}, {{0.0f, 0.0f}});
            AnimationClip* clip_b = make_root_pos_clip("BlendRootB", 2.0f, {{0.0f, 4.0f}}, {{0.0f, 0.0f}}, {{0.0f, 0.0f}});
            GameObject* o = make_go("scale-rm-blend");
            Animator* a = actor("scale-rm-blend-actor", 0, true);
            a->game_object->transform()->local_scale = {-1.0f, 1.0f, 1.0f};
            PlayableDirector* d = director(3.0, o, nullptr, 0, 0, 0, a, clip_a);
            anim::TrackOffsetSource src;
            src.track_offset = 0;
            auto& ca = d->animation_tracks[0].layers[0][0];
            ca.start = 0.0;
            ca.end = 2.0;
            ca.mix_out = 1.0;
            apply_offset(ca, src, {0.0f, 0.0f, 0.0f}, {0, 0, 0}, false);

            PlayableDirector::AnimationClipState cb{};
            cb.start = 1.0;
            cb.end = 3.0;
            cb.mix_in = 1.0;
            cb.clip_id = clip_b->instance_id;
            apply_offset(cb, src, {1.0f, 0.0f, 0.0f}, {0, 0, 0}, false);
            d->animation_tracks[0].layers[0].push_back(cb);

            player::director_play(d);
            player::director_advance(d, 0.5);  // clip_a only: -2.0
            animate();
            const bool a_only = near(x_of(a), -2.0);
            player::director_advance(d, 1.0);  // t = 1.5: 50/50 blend of (-2.0) and (-4.0 + 1.0 = -3.0) -> -2.5
            animate();
            const bool mid_blend = near(x_of(a), -2.5);
            player::director_advance(d, 1.0);  // t = 2.5: clip_b only: -3.0
            animate();
            const bool b_only = near(x_of(a), -3.0);
            expect(a_only && mid_blend && b_only,
                   "root-scale rm=true 2-clip blend: scales each clip's root_pos before offset and blending (-2.0 -> -2.5 -> -3.0)");
            player::director_stop(d);
        }
    }

    // 13. Zero-length (single-keyframe / constant-pose) AnimationClips on AnimationTracks.
    {
        auto is_finite_vec3 = [](const Vector3& v) {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
        };

        // 13a. Non-zero clip immediately followed by 0-length AnimationPlayableAsset clip (Show -> Show_Idle) with
        //      both streamed and constant curves + child visibility (m_IsActive) + LoopMode.On.
        {
            GameObject* o = make_go("zero-len-seq-dir");
            Animator* a = actor("zero-len-seq-actor");
            a->game_object->transform()->set_local_position({5.0f, -2.0f, 0.0f});
            GameObject* prop = make_go("Prop", false);
            prop->transform()->set_parent(a->game_object->transform(), false);
            const uint32_t prop_path = anim::crc32(std::string("Prop"));
            const uint32_t is_active_attr = anim::crc32(std::string("m_IsActive"));

            // Show clip (1.0 s): streamed root x 0 -> 2, constant y = 1, z = 0, constant Prop.m_IsActive = 1.
            auto d_show = std::make_shared<anim::ClipData>();
            anim::Binding b_pos;
            b_pos.path = 0;
            b_pos.attribute = anim::kTransformPosition;
            b_pos.type_id = 4;
            b_pos.curves = 3;
            b_pos.first_curve = 0;
            d_show->bindings.push_back(b_pos);
            add_curve(*d_show, {{0.0f, 0.0f}, {1.0f, 2.0f}});
            add_curve(*d_show, {{0.0f, 1.0f}});
            add_curve(*d_show, {{0.0f, 0.0f}});
            anim::Binding b_act;
            b_act.path = prop_path;
            b_act.attribute = is_active_attr;
            b_act.type_id = 1;  // GameObject
            b_act.curves = 1;
            b_act.first_curve = 3;
            d_show->bindings.push_back(b_act);
            d_show->constants = {1.0f};
            d_show->start = 0.0f;
            d_show->stop = 1.0f;
            auto* clip_show = new AnimationClip();
            clip_show->name = "Show";
            clip_show->length = 1.0f;
            clip_show->data = std::move(d_show);

            // Show_Idle clip (0.0 s): streamed x = 9, streamed y = 3, streamed z = 0, constant Prop.m_IsActive = 1.
            auto d_idle = std::make_shared<anim::ClipData>();
            d_idle->bindings.push_back(b_pos);
            add_curve(*d_idle, {{0.0f, 9.0f}});
            add_curve(*d_idle, {{0.0f, 3.0f}});
            add_curve(*d_idle, {{0.0f, 0.0f}});
            d_idle->bindings.push_back(b_act);
            d_idle->constants = {1.0f};
            d_idle->start = 0.0f;
            d_idle->stop = 0.0f;
            d_idle->loop_time = true;
            auto* clip_idle = new AnimationClip();
            clip_idle->name = "Show_Idle";
            clip_idle->length = 0.0f;
            clip_idle->loop_time = true;
            clip_idle->data = std::move(d_idle);

            PlayableDirector* pd = director(2.0, o, nullptr, 0, 0, 0, a, clip_show);
            auto& layer = pd->animation_tracks[0].layers[0];
            layer[0].start = 0.0;
            layer[0].end = 1.0;
            PlayableDirector::AnimationClipState idle_st{};
            idle_st.start = 1.0;
            idle_st.end = 2.0;
            idle_st.clip_id = clip_idle->instance_id;
            idle_st.loop = 1;  // LoopMode.On (would fmod by 0.0 if unguarded)
            layer.push_back(idle_st);

            player::director_play(pd);
            player::director_advance(pd, 0.5);
            animate();
            const Vector3 p_show = a->game_object->transform()->local_position;
            const bool show_ok = near(p_show.x, 1.0) && near(p_show.y, 1.0) && prop->active_self();

            player::director_advance(pd, 0.5);  // t = 1.0: transitions into 0-length Show_Idle
            animate();
            const Vector3 p_idle0 = a->game_object->transform()->local_position;
            const bool idle0_ok =
                is_finite_vec3(p_idle0) && near(p_idle0.x, 9.0) && near(p_idle0.y, 3.0) && prop->active_self();

            player::director_advance(pd, 0.5);  // t = 1.5: mid-way through 0-length Show_Idle
            animate();
            const Vector3 p_idle1 = a->game_object->transform()->local_position;
            const bool idle1_ok =
                is_finite_vec3(p_idle1) && near(p_idle1.x, 9.0) && near(p_idle1.y, 3.0) && prop->active_self();

            expect(show_ok && idle0_ok && idle1_ok,
                   "zero-len clip sequence (Show -> Show_Idle): holds 0-length streamed+constant pose instead of reverting to Slot::def");
            player::director_stop(pd);
        }

        // 13b. Cross-fade blend from non-zero clip into 0-length clip.
        {
            GameObject* o = make_go("zero-len-blend-dir");
            Animator* a = actor("zero-len-blend-actor");
            auto d_zero = std::make_shared<anim::ClipData>();
            anim::Binding b_pos;
            b_pos.path = 0;
            b_pos.attribute = anim::kTransformPosition;
            b_pos.type_id = 4;
            b_pos.curves = 3;
            b_pos.first_curve = 0;
            d_zero->bindings.push_back(b_pos);
            d_zero->constants = {10.0f, 0.0f, 0.0f};
            d_zero->start = 0.0f;
            d_zero->stop = 0.0f;
            auto* clip_zero = new AnimationClip();
            clip_zero->name = "ZeroConst";
            clip_zero->length = 0.0f;
            clip_zero->data = std::move(d_zero);

            PlayableDirector* pd = director(3.0, o, nullptr, 0, 0, 0, a, walk);
            auto& layer = pd->animation_tracks[0].layers[0];
            layer[0].start = 0.0;
            layer[0].end = 2.0;
            layer[0].mix_out = 1.0;
            PlayableDirector::AnimationClipState c2{};
            c2.start = 1.0;
            c2.end = 3.0;
            c2.mix_in = 1.0;
            c2.clip_id = clip_zero->instance_id;
            layer.push_back(c2);

            player::director_play(pd);
            player::director_advance(pd, 1.5);  // 50/50 mix of walk(1.5)=1.5 and clip_zero(0)=10.0 -> 5.75
            animate();
            const bool mid_ok = std::isfinite(x_of(a)) && near(x_of(a), 5.75);
            player::director_advance(pd, 1.0);  // t = 2.5: clip_zero only -> 10.0
            animate();
            const bool end_ok = std::isfinite(x_of(a)) && near(x_of(a), 10.0);
            expect(mid_ok && end_ok, "zero-len clip blend: cross-fades cleanly into 0-length constant clip (5.75 -> 10.0)");
            player::director_stop(pd);
        }

        // 13c. 0-length m_InfiniteClip (constant curve + SpriteRenderer color alpha), both with a non-zero timeline
        //      duration and as the sole 0-duration timeline track evaluated at t = 0 and later times.
        {
            GameObject* o = make_go("zero-len-inf-dir");
            Animator* a = actor("zero-len-inf-actor");
            a->game_object->transform()->set_local_position({5.0f, 0.0f, 0.0f});
            auto* sr = new render::SpriteRenderer();
            sr->color = {1.0f, 1.0f, 1.0f, 1.0f};
            a->game_object->add_component(sr);

            auto d_inf = std::make_shared<anim::ClipData>();
            anim::Binding b_pos;
            b_pos.path = 0;
            b_pos.attribute = anim::kTransformPosition;
            b_pos.type_id = 4;
            b_pos.curves = 3;
            b_pos.first_curve = 0;
            d_inf->bindings.push_back(b_pos);
            anim::Binding b_alpha;
            b_alpha.path = 0;
            b_alpha.attribute = anim::crc32(std::string("m_Color.a"));
            b_alpha.type_id = int32_t(ClassID::SpriteRenderer);
            b_alpha.curves = 1;
            b_alpha.first_curve = 3;
            d_inf->bindings.push_back(b_alpha);
            d_inf->constants = {7.5f, 1.25f, 0.0f, 0.25f};
            d_inf->start = 0.0f;
            d_inf->stop = 0.0f;
            auto* clip_inf = new AnimationClip();
            clip_inf->name = "ZeroInfinite";
            clip_inf->length = 0.0f;
            clip_inf->data = std::move(d_inf);

            // Non-zero timeline duration (e.g. alongside another track) and 0-duration sole track.
            for (double tdur : {1.0, 0.0}) {
                a->game_object->transform()->set_local_position({5.0f, 0.0f, 0.0f});
                sr->color.a = 1.0f;
                PlayableDirector* pd = director(tdur, o, nullptr, 0, 0, 0, a, clip_inf);
                auto& c = pd->animation_tracks[0].layers[0][0];
                c.start = 0.0;
                c.end = 0.0;
                c.infinite = true;
                c.pre_time = c.post_time = std::numeric_limits<double>::infinity();
                c.loop = 2;

                player::director_play(pd);
                animate();
                const Vector3 p0 = a->game_object->transform()->local_position;
                const bool t0_ok = is_finite_vec3(p0) && near(p0.x, 7.5) && near(p0.y, 1.25) && near(sr->color.a, 0.25);
                player::director_advance(pd, 0.5);
                animate();
                const Vector3 p1 = a->game_object->transform()->local_position;
                const bool time_ok = tdur > 0.0 ? near(pd->time, 0.5) : near(pd->time, 0.0);
                const bool t1_ok = time_ok && is_finite_vec3(p1) && near(p1.x, 7.5) && near(p1.y, 1.25) &&
                                   near(sr->color.a, 0.25);
                expect(t0_ok && t1_ok,
                       tdur > 0.0 ? "zero-len infinite clip (timeline dur 1.0): applies constant pos + alpha at t=0 and t=0.5"
                                  : "zero-len infinite clip (sole track dur 0.0): applies constant pos + alpha at t=0 and t=0.5");
                player::director_stop(pd);
            }
        }

        // 13d. 0-length clip with Hold/Loop/PingPong/Continue extrapolation, time_scale, clip_in, and loop_blend
        //      (loop_phase guard): zero NaNs and exact sampling at t = 0.
        {
            auto d_lp = std::make_shared<anim::ClipData>();
            anim::Binding b_pos;
            b_pos.path = 0;
            b_pos.attribute = anim::kTransformPosition;
            b_pos.type_id = 4;
            b_pos.curves = 3;
            b_pos.first_curve = 0;
            d_lp->bindings.push_back(b_pos);
            add_curve(*d_lp, {{0.0f, 4.0f}});
            add_curve(*d_lp, {{0.0f, -3.0f}});
            add_curve(*d_lp, {{0.0f, 0.0f}});
            d_lp->start = 0.5f;
            d_lp->stop = 0.5f;
            d_lp->loop_time = true;
            // Force non-empty loop_deltas to directly test ClipData::loop_phase() div-by-zero guard.
            d_lp->loop_deltas = {{1.0f, 2.0f, 3.0f, 0.0f}};
            expect(d_lp->loop_phase(0.0f) == 0.0f && d_lp->loop_phase(0.5f) == 0.0f &&
                       std::isfinite(d_lp->loop_phase(1.0f)),
                   "ClipData::loop_phase() returns finite 0.0f when stop <= start even with non-empty loop_deltas");

            auto* clip_lp = new AnimationClip();
            clip_lp->name = "ZeroLoopBlend";
            clip_lp->length = 0.0f;
            clip_lp->loop_time = true;
            clip_lp->data = std::move(d_lp);

            for (int32_t mode : {1 /* Hold */, 2 /* Loop */, 3 /* PingPong */, 4 /* Continue */}) {
                GameObject* o = make_go("zero-len-extrap-dir");
                Animator* a = actor("zero-len-extrap-actor");
                PlayableDirector* pd = director(3.0, o, nullptr, 0, 0, 0, a, clip_lp);
                auto& c = pd->animation_tracks[0].layers[0][0];
                c.start = 1.0;
                c.end = 2.0;
                c.clip_in = 0.3;
                c.time_scale = 2.0;
                c.loop = 1;  // LoopMode.On
                c.pre_mode = mode;
                c.post_mode = mode;
                anim::calculate_extrapolation_times(pd->animation_tracks[0].layers[0]);

                player::director_play(pd);
                // Pre-extrapolation at t = 0.25, inside at t = 1.5, post-extrapolation at t = 2.5.
                player::director_advance(pd, 0.25);
                animate();
                const Vector3 p_pre = a->game_object->transform()->local_position;
                player::director_advance(pd, 1.25);
                animate();
                const Vector3 p_in = a->game_object->transform()->local_position;
                player::director_advance(pd, 1.0);
                animate();
                const Vector3 p_post = a->game_object->transform()->local_position;
                const bool ok = is_finite_vec3(p_pre) && is_finite_vec3(p_in) && is_finite_vec3(p_post) &&
                                near(p_pre.x, 4.0) && near(p_pre.y, -3.0) && near(p_in.x, 4.0) &&
                                near(p_in.y, -3.0) && near(p_post.x, 4.0) && near(p_post.y, -3.0);
                char msg[160];
                std::snprintf(msg, sizeof msg,
                              "zero-len clip extrap mode=%d with loop+loop_blend+clip_in+time_scale: finite exact pose",
                              mode);
                expect(ok, msg);
                player::director_stop(pd);
            }
        }

        // 13e. Truly empty 0-length clip (animation_clip_empty == true): does not crash or emit NaNs.
        {
            auto d_empty = std::make_shared<anim::ClipData>();
            d_empty->start = 0.0f;
            d_empty->stop = 0.0f;
            auto* clip_empty = new AnimationClip();
            clip_empty->name = "TrulyEmptyZero";
            clip_empty->length = 0.0f;
            clip_empty->data = std::move(d_empty);

            GameObject* o = make_go("zero-len-empty-dir");
            Animator* a = actor("zero-len-empty-actor");
            a->game_object->transform()->set_local_position({5.0f, 0.0f, 0.0f});
            PlayableDirector* pd = director(2.0, o, nullptr, 0, 0, 0, a, walk);
            auto& layer = pd->animation_tracks[0].layers[0];
            layer[0].start = 0.0;
            layer[0].end = 1.0;
            PlayableDirector::AnimationClipState ce{};
            ce.start = 1.0;
            ce.end = 2.0;
            ce.clip_id = clip_empty->instance_id;
            ce.loop = 1;
            layer.push_back(ce);

            player::director_play(pd);
            player::director_advance(pd, 0.5);
            animate();
            const bool walk_ok = near(x_of(a), 0.5);
            player::director_advance(pd, 1.0);  // t = 1.5: empty 0-length clip -> reverts to Slot::def (5.0), no crash/NaN
            animate();
            const Vector3 p = a->game_object->transform()->local_position;
            expect(walk_ok && is_finite_vec3(p) && near(p.x, 5.0),
                   "truly empty 0-length clip after walk: cleanly skipped, reverts to Slot::def (5.0) without NaN");
            player::director_stop(pd);

            // Empty 0-length clip marked infinite: also cleanly skipped without crashing or disturbing rest pose.
            a->game_object->transform()->set_local_position({5.0f, 0.0f, 0.0f});
            PlayableDirector* pd2 = director(1.0, o, nullptr, 0, 0, 0, a, clip_empty);
            auto& ci = pd2->animation_tracks[0].layers[0][0];
            ci.infinite = true;
            ci.pre_time = ci.post_time = std::numeric_limits<double>::infinity();
            player::director_play(pd2);
            player::director_advance(pd2, 0.5);
            animate();
            const Vector3 p2 = a->game_object->transform()->local_position;
            expect(is_finite_vec3(p2) && near(p2.x, 5.0),
                   "truly empty 0-length infinite clip: cleanly skipped without NaN or modifying rest pose");
            player::director_stop(pd2);
        }
    }

    // 14. PlayableDirector lifecycle & ActivationTrack hitch step-over parity with Unity 6000.3.
    {
        // 14a. SetActive(false) while playing destroys graph, preserves time, defers ActivationTrack post-playback,
        //      and releases AnimationTrack ownership so a controller-driven Animator resumes.
        {
            GameObject* o = make_go("lc-deact-dir");
            GameObject* rev = make_go("lc-deact-rev", false);
            Animator* a = actor("lc-deact-actor");
            a->controller = idle_controller();
            a->game_object->transform()->set_local_position({10.0f, 0.0f, 0.0f});
            PlayableDirector* pd = director(2.0, o, rev, 2 /* Revert */, 0.0, 1.0, a, walk);
            pd->initial_state = 1;
            player::director_play(pd);
            player::director_advance(pd, 0.3);
            animate();
            const bool playing_ok = pd->graph_active && pd->play_state == 1 && rev->active_self() && near(x_of(a), 0.3);

            player::set_active(o, false);
            const bool deact_deferred =
                !pd->graph_active && pd->play_state == 0 && near(pd->time, 0.3) && rev->active_self() &&
                anim::timeline_director(a) == 0;
            player::flush_director_post_playback();
            const bool deact_flushed = !rev->active_self() && near(pd->time, 0.3);
            expect(playing_ok && deact_deferred && deact_flushed,
                   "lifecycle SetActive(false): destroys graph, preserves time, defers Revert post-playback, releases Animator");

            // Reactivating a playOnAwake director replays from initial_time (0.0).
            player::set_active(o, true);
            expect(pd->graph_active && pd->play_state == 1 && near(pd->time, 0.0),
                   "lifecycle SetActive(true): playOnAwake director replays from initial_time");
            player::director_stop(pd);
            player::flush_director_post_playback();
        }

        // 14b. director.enabled = false pauses graph without destroying it or running ActivationTrack post-playback,
        //      releases AnimationTrack ownership, and enabled = true resumes from the paused time.
        {
            GameObject* o = make_go("lc-dis-dir");
            GameObject* rev = make_go("lc-dis-rev", false);
            Animator* a = actor("lc-dis-actor");
            PlayableDirector* pd = director(2.0, o, rev, 2 /* Revert */, 0.0, 1.0, a, walk);
            pd->initial_state = 0;
            player::director_play(pd);
            player::director_advance(pd, 0.4);
            animate();
            const uint32_t ver_before = pd->graph_version;

            player::set_behaviour_enabled(pd, false);
            player::flush_director_post_playback();
            const bool dis_ok = pd->graph_active && pd->graph_version == ver_before && pd->play_state == 0 &&
                                near(pd->time, 0.4) && rev->active_self() && anim::timeline_director(a) == 0;

            player::set_behaviour_enabled(pd, true);
            const bool reen_ok =
                pd->graph_active && pd->graph_version == ver_before && pd->play_state == 1 && near(pd->time, 0.4);
            expect(dis_ok && reen_ok,
                   "lifecycle enabled=false/true: pauses graph without post-playback, releases Animator, resumes same graph");
            player::director_stop(pd);
            player::flush_director_post_playback();
        }

        // 14c. Evaluate() on a stopped director with a playableAsset creates a valid paused graph and releases Animator,
        //      and subsequent Stop()/SetActive(false)/Destroy() flush ActivationTrack Revert post-playback.
        for (int how = 0; how < 3; how++) {
            GameObject* o = make_go("lc-eval-dir");
            GameObject* rev = make_go("lc-eval-rev", false);
            Animator* a = actor("lc-eval-actor");
            auto* dummy_asset = new Object(ClassID::Object);
            PlayableDirector* pd = director(2.0, o, rev, 2 /* Revert */, 0.0, 1.0, a, walk);
            pd->playable_asset_id = dummy_asset->instance_id;
            pd->time = 0.5;
            player::director_evaluate(pd);
            const bool eval_ok = pd->graph_active && pd->play_state == 0 && rev->active_self() &&
                                 near(x_of(a), 0.5) && anim::timeline_director(a) == 0;
            if (how == 0) player::director_stop(pd);
            else if (how == 1) player::set_active(o, false);
            else player::destroy_immediate(pd);
            const bool deferred_ok = rev->active_self();
            player::flush_director_post_playback();
            const bool reverted_ok = !rev->active_self();
            static const char* const labels[3] = {
                "lifecycle stopped Evaluate() + Stop(): creates valid paused graph, releases Animator, reverts on flush",
                "lifecycle stopped Evaluate() + SetActive(false): creates valid paused graph, releases Animator, reverts on flush",
                "lifecycle stopped Evaluate() + Destroy(): creates valid paused graph, releases Animator, reverts on flush",
            };
            expect(eval_ok && deferred_ok && reverted_ok, labels[how]);
        }

        // 14d. ActivationTrack hitch step-over: a short clip [0.21, 0.24) completely between prev (0.20) and cur (0.25)
        //      is NOT activated (Unity evaluates point-in-time cur >= start && cur < end).
        {
            GameObject* o = make_go("lc-hitch-dir");
            GameObject* t = make_go("lc-hitch-target", false);
            PlayableDirector* pd = director(1.0, o, t, 2 /* Revert */, 0.21, 0.24, nullptr, nullptr);
            player::director_play(pd);
            player::director_advance(pd, 0.20);
            const bool at_20 = !t->active_self();
            player::director_advance(pd, 0.05);  // steps directly over [0.21, 0.24) to 0.25
            const bool at_25 = !t->active_self();
            expect(at_20 && at_25,
                   "ActivationTrack hitch step-over [0.21, 0.24) from 0.20 to 0.25: target stays inactive");
            player::director_stop(pd);
            player::flush_director_post_playback();
        }
    }

    flush_graveyard();
    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
