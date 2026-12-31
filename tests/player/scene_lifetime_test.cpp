// Headless tests of the player's object lifetime rules, linked against the whole runtime with no managed
// runtime loaded (managed::find_class finds nothing, so scene events reach only the test observer):
// - the scene load's log line names the frame it loads in, "[before frame 0]" for the first scene;
// - managed::wrapper_of / return_object / bind_wrapper refuse retired (graveyard) objects;
// - Animator::avatar is held by instance id and reads null once the avatar is retired;
// - still_referenced_scene_objects() keeps what survivors reach through native references, transitively (a director
//   binding's material and its shader and texture, what its exposed references name, an animator's override controller, its base controller and clips,
//   camera targets, global shader textures, MaterialPropertyBlock textures), and never treats a doomed object (an
//   embedded ScriptableObject, a doomed material) as a root;
// - scene unload reclaims only the scene file's objects that were never wrapped and aren't natively reachable, and
//   never a component attached to a surviving GameObject;
// - a destroyed texture is cleared from MaterialPropertyBlocks;
// - activeSceneChanged fires once per real change, old -> new, never towards handle 0; a Single load reports it
//   after Awake/OnEnable and before sceneLoaded; an additive load's SetActiveScene reports at once.
// - ActivationTrack clips at the timeline's end: a timeline based on its clips ends one tick before its last clip, so
//   a clip that runs to the end is on there (Hold, None's last evaluation) and LeaveAsIs keeps it on after the stop; a
//   fixed-length timeline's clip that ends exactly at the fixed duration is off there, as in Unity.
// - Time.timeSinceLevelLoad and the shaders' clock count from the last Single load; an additive load leaves them.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include "animation/objects.h"
#include "core/object.h"
#include "player/director.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/lighting.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "text/font.h"
#include "test_runner.h"

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

std::vector<std::pair<int32_t, int32_t>> g_scene_events;

void on_active_scene_changed(int32_t prev, int32_t next) { g_scene_events.push_back({prev, next}); }

// The order of scene messages in a load: "awake:<h>", "active:<prev>-><next>", "loaded:<h>".
std::vector<std::string> g_order;

void order_active(int32_t prev, int32_t next) {
    g_order.push_back("active:" + std::to_string(prev) + "->" + std::to_string(next));
}
void order_loaded(int32_t h) { g_order.push_back("loaded:" + std::to_string(h)); }
void order_awake(int32_t h) { g_order.push_back("awake:" + std::to_string(h)); }
void awake_sets_itself_active(int32_t h) {
    order_awake(h);
    radical::player::set_active_scene(h);
}

}  // namespace

RADICAL_TEST_MAIN() {
    using namespace radical;

    // 0. The scene load's log line, which tools read a load's frame from.
    {
        expect(player::scene_load_log_line(8, "TutorialLevel", 1, 9, 1916, 1748, 11404) ==
                   "LoadScene(8 'TutorialLevel', mode=Additive) -> handle 9 (1916 GameObjects, 1748 scripts) "
                   "[frame 11404]",
               "a load in the frame loop names its frame");
        expect(player::scene_load_log_line(0, "GameStartup", 0, 1, 3, 2, -1) ==
                   "LoadScene(0 'GameStartup', mode=Single) -> handle 1 (3 GameObjects, 2 scripts) [before frame 0]",
               "the first scene loads before frame 0");
    }

    // 1. Wrappers are never made, returned or bound for a retired object: its wrapper was released at retire, and
    //    a new one would leak its slot and dangle once the graveyard frees the object.
    {
        auto* mat = new render::Material();
        retire_object(mat);
        expect(mat->is_destroyed(), "retire_object marks the object destroyed");
        expect(managed::wrapper_of(mat) == nullptr, "wrapper_of(retired) is null");
        expect(managed::return_object(mat) == 0, "return_object(retired) is 0");
        // Never dereferenced: bind_wrapper must refuse before it looks at the wrapper.
        managed::bind_wrapper(mat, reinterpret_cast<Il2CppObject*>(uintptr_t(0x10)));
        expect(mat->wrapper_slot.load() == 0 && mat->wrapper_handle.load() == nullptr,
               "bind_wrapper(retired, w) binds nothing");
        flush_graveyard();
        expect(graveyard_size() == 0, "flush_graveyard frees the retired object");
    }

    // 2. Animator::avatar is an instance id: a retired avatar reads as null, never as a dangling pointer.
    {
        auto* anim = new Animator();
        auto* avatar = new Placeholder();
        anim->set_avatar(avatar);
        expect(anim->avatar() == avatar, "Animator::avatar() resolves the avatar by instance id");
        retire_object(avatar);
        expect(anim->avatar() == nullptr, "Animator::avatar() is null once the avatar is retired");
        flush_graveyard();
        expect(anim->avatar() == nullptr, "Animator::avatar() stays null after the graveyard flush");
        delete anim;
    }

    // 3. Scene unload reachability.
    {
        // The scene's standalone objects.
        auto* shader = new render::Shader();
        auto* tex = new render::Texture2D();
        auto* mat = new render::Material();
        mat->shader = shader;
        mat->props.set_texture(render::property_id("_MainTex"), tex);
        auto* lonely = new render::Texture2D();
        auto* doomed_tex = new render::Texture2D();
        auto* doomed_mat = new render::Material();  // references doomed_tex, but nothing outside reaches it
        doomed_mat->props.set_texture(render::property_id("_MainTex"), doomed_tex);
        auto* rt = new render::RenderTexture();
        auto* clip = new AnimationClip();
        auto* base = new RuntimeAnimatorController(ClassID::AnimatorController);
        base->clips.push_back(clip);
        auto* override_clip = new AnimationClip();
        auto* aoc = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
        aoc->base_controller = base;
        aoc->overrides.push_back({clip, override_clip});
        auto* avatar = new Placeholder();
        auto* global_tex = new render::Texture2D();
        auto* embedded_so = new MonoBehaviour();  // a ScriptableObject embedded in the scene file: no GameObject
        auto* so_target = new render::Texture2D();
        auto* block_tex = new render::Texture2D();
        auto* exposed = new MonoBehaviour();  // what a director's exposed reference names (a shot's camera)
        exposed->game_object = nullptr;
        std::vector<Object*> doomed = {shader,     tex,         mat,       lonely,        doomed_tex, doomed_mat,
                                       rt,         clip,        base,      override_clip, aoc,        avatar,
                                       global_tex, embedded_so, so_target, block_tex,     exposed};

        // Survivors.
        auto* pd = new PlayableDirector();
        pd->scene_bindings.push_back({0, mat->instance_id});
        pd->exposed_references.push_back({-1188503878, exposed->instance_id});
        auto* cam = new Camera();
        cam->target_texture = rt;
        auto* anim = new Animator();
        anim->controller = aoc;
        anim->set_avatar(avatar);
        const int32_t global_id = render::property_id("_SceneLifetimeTestGlobal");
        render::global_properties().set_texture(global_id, global_tex);
        render::MaterialPropertyBlock* block = render::create_property_block_for_test();
        block->props.set_texture(render::property_id("_MainTex"), block_tex);

        const std::unordered_set<Object*> kept = player::still_referenced_scene_objects(doomed);
        auto has = [&](Object* o) { return kept.count(o) != 0; };
        expect(has(mat), "a director binding keeps the scene's material");
        expect(has(exposed), "a director's exposed reference keeps what it names");
        expect(has(shader) && has(tex), "a kept material keeps its shader and its texture");
        expect(has(rt), "a surviving camera keeps its target texture");
        expect(has(aoc) && has(base) && has(clip) && has(override_clip),
               "an animator keeps its override controller, the base controller and every clip");
        expect(has(avatar), "an animator keeps its avatar");
        expect(has(global_tex), "a global shader texture is kept");
        expect(has(block_tex), "a MaterialPropertyBlock's texture is kept");
        expect(!has(lonely), "an unreferenced texture is reclaimed");
        expect(!has(doomed_mat) && !has(doomed_tex), "a doomed material is not a root for its texture");
        expect(!has(embedded_so) && !has(so_target), "an embedded ScriptableObject is reclaimed, and is not a root");
        expect(kept.size() == 12, "nothing else is kept");

        // A destroyed texture is cleared from the blocks that hold it.
        auto* gone_tex = new render::Texture2D();
        const int32_t gone_id = render::property_id("_SceneLifetimeTestGone");
        block->props.set_texture(gone_id, gone_tex);
        player::destroy_immediate(gone_tex);
        bool cleared = false;
        for (const auto& [id, v] : block->props.all())
            if (id == gone_id) cleared = v.texture() == nullptr;
        expect(cleared, "a destroyed texture is cleared from a MaterialPropertyBlock");

        render::destroy_property_block_for_test(block);
        render::global_properties().erase(global_id);
        delete pd;
        delete cam;
        delete anim;
        for (auto it = doomed.rbegin(); it != doomed.rend(); ++it) delete *it;
    }

    // 4. activeSceneChanged: once per real change, old -> new, never with handle 0 or a scene being unloaded.
    {
        player::set_active_scene_changed_observer_for_test(on_active_scene_changed);
        const int32_t a = player::add_empty_scene_for_test("A");
        const int32_t b = player::add_empty_scene_for_test("B");
        expect(player::active_scene_handle() == a, "the first scene is active (no event for it)");
        expect(g_scene_events.empty(), "registering scenes sends no activeSceneChanged");
        expect(player::set_active_scene(b), "SetActiveScene(B) succeeds");
        expect(g_scene_events.size() == 1 && g_scene_events[0] == std::make_pair(a, b), "one event, A -> B");
        expect(player::set_active_scene(b), "SetActiveScene(B) again succeeds");
        expect(g_scene_events.size() == 1, "setting the active scene again sends nothing");
        expect(!player::set_active_scene(0) && !player::set_active_scene(-1), "SetActiveScene(invalid) fails");
        expect(player::unload_scene_runtime(b), "unloading the active scene B succeeds");
        expect(player::active_scene_handle() == a, "A becomes active");
        expect(g_scene_events.size() == 2 && g_scene_events[1] == std::make_pair(b, a), "one more event, B -> A");
        expect(player::unload_scene_runtime(a), "unloading the last scene A succeeds");
        expect(g_scene_events.size() == 2, "no event towards handle 0 when the last scene goes");
        const int32_t c = player::add_empty_scene_for_test("C");
        expect(player::active_scene_handle() == c, "a new scene becomes active");
        player::set_active_scene_changed_observer_for_test(nullptr);
    }

    // 5. Scene unload reclaims only the scene file's never-wrapped, natively unreachable objects.
    {
        auto* lonely = new render::Texture2D();
        auto* wrapped = new render::Texture2D();
        // A wrapper exists (a fake handle: has_wrapper only reads the field; cleared before delete).
        wrapped->wrapper_handle.store(reinterpret_cast<void*>(uintptr_t(0x10)));
        auto* kept_by_cam = new render::RenderTexture();
        auto* go = new GameObject();  // a GameObject that survives the unload (e.g. moved to another scene)
        auto* attached = new Placeholder();
        attached->component = true;
        attached->game_object = go;
        go->components.push_back(attached);
        auto* cam = new Camera();
        cam->target_texture = kept_by_cam;
        const int32_t lonely_id = lonely->instance_id;
        const int32_t s = player::add_empty_scene_for_test("Reclaim", {lonely, wrapped, kept_by_cam, attached});
        expect(player::unload_scene_runtime(s), "unloading the scene succeeds");
        expect(find_object(lonely_id) == nullptr, "an unwrapped, unreferenced texture is reclaimed");
        expect(!wrapped->is_destroyed(), "a texture a script has seen (wrapped) is kept");
        expect(!kept_by_cam->is_destroyed(), "a texture a surviving camera targets is kept");
        expect(!attached->is_destroyed(), "a component attached to a surviving GameObject is kept");
        wrapped->wrapper_handle.store(nullptr);
        delete cam;
        delete kept_by_cam;
        delete wrapped;
        delete attached;
        delete go;
        flush_graveyard();
    }

    // 6. activeSceneChanged around LoadScene.
    {
        player::set_active_scene_changed_observer_for_test(order_active);
        player::set_scene_loaded_observer_for_test(order_loaded);
        const int32_t old_active = player::active_scene_handle();
        // Single: one old -> new, after Awake/OnEnable and before sceneLoaded; never old -> 0.
        g_order.clear();
        const int32_t s1 = player::load_empty_scene_for_test("Single", 0, order_awake);
        const std::vector<std::string> want_single = {
            "awake:" + std::to_string(s1), "active:" + std::to_string(old_active) + "->" + std::to_string(s1),
            "loaded:" + std::to_string(s1)};
        expect(g_order == want_single, "Single load: Awake, activeSceneChanged old -> new, sceneLoaded");
        // Additive: no event unless the scene is made active; a SetActiveScene in Awake reports at once.
        g_order.clear();
        const int32_t s2 = player::load_empty_scene_for_test("Additive", 1, order_awake);
        const std::vector<std::string> want_add = {"awake:" + std::to_string(s2), "loaded:" + std::to_string(s2)};
        expect(g_order == want_add && player::active_scene_handle() == s1,
               "Additive load: no activeSceneChanged, the active scene stays");
        g_order.clear();
        const int32_t s3 = player::load_empty_scene_for_test("AdditiveActive", 1, awake_sets_itself_active);
        const std::vector<std::string> want_add_active = {
            "awake:" + std::to_string(s3), "active:" + std::to_string(s1) + "->" + std::to_string(s3),
            "loaded:" + std::to_string(s3)};
        expect(g_order == want_add_active, "Additive load whose Awake calls SetActiveScene: one event, at once");
        // Single over three scenes: one event, from the last reported scene.
        g_order.clear();
        const int32_t s4 = player::load_empty_scene_for_test("Single2", 0, nullptr);
        const std::vector<std::string> want_single2 = {"active:" + std::to_string(s3) + "->" + std::to_string(s4),
                                                       "loaded:" + std::to_string(s4)};
        expect(g_order == want_single2, "Single load over three scenes: one activeSceneChanged");
        player::set_active_scene_changed_observer_for_test(nullptr);
        player::set_scene_loaded_observer_for_test(nullptr);
    }

    // 7. ActivationTrack clips at the timeline's end (a cutscene leaving something active for good).
    {
        const double based = player::timeline_asset_duration(0, 0.0, 2.0);
        expect(based < 2.0 && based > 2.0 - 1e-9, "BasedOnClips: the duration is one tick before the clips' end");
        expect(player::timeline_asset_duration(1, 3.0, 2.0) == 3.0, "FixedLength: the duration is the fixed one");
        // Timeline's DiscreteTime arithmetic: the end rounded to 1e-12 s ticks, one tick off (a float 59/60 s clip).
        expect(player::timeline_asset_duration(0, 0.0, double(59.0f / 60.0f)) == double(983333349227LL) * 1e-12,
               "BasedOnClips: in Timeline's ticks (0.983333349227 for a 59/60 s clip)");
        // One director per mode, each with a clip to the end and one that ends earlier, LeaveAsIs.
        for (int mode = 0; mode < 2; mode++) {
            auto* go_to_end = new GameObject();
            go_to_end->add_component(new Transform());
            auto* go_early = new GameObject();
            go_early->add_component(new Transform());
            auto* pd = new PlayableDirector();
            pd->tracks_parsed = true;  // the tracks below stand for a parsed TimelineAsset
            pd->duration = player::timeline_asset_duration(mode, 2.0, 2.0);
            PlayableDirector::ActivationTrackState to_end;
            to_end.target_id = go_to_end->instance_id;
            to_end.post_playback_state = 3;  // LeaveAsIs
            to_end.clips.push_back({1.0, 2.0});
            PlayableDirector::ActivationTrackState early = to_end;
            early.target_id = go_early->instance_id;
            early.clips = {{0.5, 1.5}};
            pd->activation_tracks = {to_end, early};
            player::director_play(pd);
            player::director_evaluate(pd);  // Play() applies nothing itself (its first directors' pass would)
            const bool clips = mode == 0;
            expect(!go_to_end->active_self() && !go_early->active_self(), "before their clips, both are inactive");
            pd->time = 1.25;
            player::director_evaluate(pd);
            expect(go_to_end->active_self() && go_early->active_self(), "inside their clips, both are active");
            pd->time = pd->duration;  // where Hold stays, and None's last evaluation
            player::director_evaluate(pd);
            expect(go_to_end->active_self() == clips, clips ? "BasedOnClips: at the end, a clip to the end is on"
                                                     : "FixedLength: a clip ending at the fixed duration is off there");
            expect(!go_early->active_self(), "a clip that ended earlier is off at the end");
            player::director_stop(pd);
            expect(go_to_end->active_self() == clips && !go_early->active_self(), "LeaveAsIs keeps the end's state after the stop");
        }
    }

    // Tags: GameObject.FindGameObjectsWithTag sees active scene objects with the tag, by instance id; not inactive
    // ones (themselves or through a parent), not prefab assets, not other tags.
    {
        auto tagged = [](const char* name, const char* tag, Transform* parent) {
            auto* go = new GameObject();
            go->name = name;
            go->set_tag(tag);
            auto* t = new Transform();
            go->add_component(t);
            if (parent) t->set_parent(parent, false);
            return go;
        };
        GameObject* a = tagged("a", "Enemy", nullptr);
        GameObject* b = tagged("b", "Enemy", nullptr);
        GameObject* off_parent = tagged("off", "Untagged", nullptr);
        GameObject* c = tagged("c", "Enemy", off_parent->transform());
        off_parent->set_active_self(false);
        GameObject* asset = tagged("asset", "Enemy", nullptr);
        asset->persistent_asset = true;
        tagged("d", "Player", nullptr);
        std::vector<GameObject*> found = player::game_objects_with_tag("Enemy");
        expect(found.size() == 2 && found[0] == b && found[1] == a && b->instance_id < a->instance_id,
               "FindGameObjectsWithTag: active Enemy objects sorted by ascending instance_id");
        expect(player::find_game_object_with_tag("Enemy") == b,
               "FindWithTag: returns the matching GameObject with smallest instance_id");
        expect(c->tag() == "Enemy" && player::game_objects_with_tag("Nope").empty() &&
                   player::find_game_object_with_tag("Nope") == nullptr &&
                   player::game_objects_with_tag("").empty(),
               "an inactive parent hides a tagged child; an unused or empty tag finds none");

        // Re-enabling the inactive parent exposes the tagged child without re-tagging; disabling hides again.
        off_parent->set_active_self(true);
        found = player::game_objects_with_tag("Enemy");
        expect(found.size() == 3 && found[0] == c && found[1] == b && found[2] == a,
               "enabling parent exposes tagged child in instance_id order");
        b->set_active_self(false);
        found = player::game_objects_with_tag("Enemy");
        expect(found.size() == 2 && found[0] == c && found[1] == a && player::find_game_object_with_tag("Enemy") == c,
               "disabling self hides from FindGameObjectsWithTag and FindWithTag");
        b->set_active_self(true);

        // Tag mutations: Enemy -> Boss -> Untagged -> Enemy (and swap-and-pop removal preserves order).
        GameObject* e1 = tagged("e1", "Enemy", nullptr);
        GameObject* e2 = tagged("e2", "Enemy", nullptr);
        b->set_tag("Boss");
        found = player::game_objects_with_tag("Enemy");
        expect(found.size() == 4 && found[0] == e2 && found[1] == e1 && found[2] == c && found[3] == a,
               "re-tagging removes from old bucket without disturbing order of remaining matches");
        std::vector<GameObject*> bosses = player::game_objects_with_tag("Boss");
        expect(bosses.size() == 1 && bosses[0] == b && player::find_game_object_with_tag("Boss") == b,
               "re-tagging inserts into new tag bucket");
        b->set_tag("Untagged");
        expect(b->tag_index_slot_for_test() == ~uint32_t(0),
               "removing sole/tail element resets tag_index_slot_ to ~0u");
        expect(player::game_objects_with_tag("Boss").empty() && player::find_game_object_with_tag("Boss") == nullptr,
               "re-tagging to Untagged removes from non-zero tag bucket");
        std::vector<GameObject*> untagged = player::game_objects_with_tag("Untagged");
        expect(std::find(untagged.begin(), untagged.end(), b) != untagged.end() &&
                   std::find(untagged.begin(), untagged.end(), off_parent) != untagged.end() &&
                   std::find(untagged.begin(), untagged.end(), a) == untagged.end(),
               "Untagged query returns active Untagged objects and excludes tagged ones");
        b->set_tag("Enemy");

        // Deferred destroy (destroying flag) and retirement/deletion exclude objects immediately.
        e1->destroying = true;
        found = player::game_objects_with_tag("Enemy");
        expect(found.size() == 4 && std::find(found.begin(), found.end(), e1) == found.end(),
               "destroying GameObject is excluded from tag queries");
        retire_object(e1);
        retire_object(e2);
        found = player::game_objects_with_tag("Enemy");
        expect(found.size() == 3 && found[0] == c && found[1] == b && found[2] == a,
               "retire_object removes GameObject from tag bucket");

        // Direct delete removes from tag bucket cleanly.
        GameObject* temp = tagged("temp", "TempTag", nullptr);
        expect(player::find_game_object_with_tag("TempTag") == temp, "direct-delete object found before delete");
        delete temp;
        expect(player::game_objects_with_tag("TempTag").empty() && player::find_game_object_with_tag("TempTag") == nullptr,
               "direct delete removes object from tag bucket");

        // Scene unload clears scene objects from tag buckets while keeping DontDestroyOnLoad objects.
        player::load_empty_scene_for_test("TagSceneA", 0, nullptr);
        const int32_t scene_a = player::active_scene_handle();
        GameObject* sa = tagged("sa", "SceneTag", nullptr);
        sa->scene_handle = scene_a;
        GameObject* ddol = tagged("ddol", "SceneTag", nullptr);
        ddol->scene_handle = -1;
        found = player::game_objects_with_tag("SceneTag");
        expect(found.size() == 2 && found[0] == ddol && found[1] == sa,
               "scene and DDOL objects both found before scene unload");
        player::load_empty_scene_for_test("TagSceneB", 0, nullptr);
        found = player::game_objects_with_tag("SceneTag");
        expect(found.size() == 1 && found[0] == ddol && player::find_game_object_with_tag("SceneTag") == ddol,
               "scene unload removes scene objects from tag bucket and preserves DDOL objects");
        retire_object(ddol);
        retire_object(a);
        retire_object(b);
        retire_object(c);
        retire_object(off_parent);
        retire_object(asset);
    }

    flush_graveyard();
    // Time since level load: reset by a Single load, not by an additive one; the shaders' _Time follows it.
    {
        player::state.time = 10;
        player::load_empty_scene_for_test("Clock", 0, nullptr);
        player::state.time = 12.5;
        expect(player::state.time_since_level_load() == 2.5 && render::shader_time() == 2.5f,
               "after a Single load, timeSinceLevelLoad and _Time count from the load");
        player::load_empty_scene_for_test("ClockAdditive", 1, nullptr);
        player::state.time = 13;
        expect(player::state.time_since_level_load() == 3 && render::shader_time() == 3.0f,
               "an additive load doesn't reset them");
        player::state.time_scale = 0;
        player::set_active_scene_changed_observer_for_test([](int32_t, int32_t) {
            expect(player::state.time_since_level_load() == 0 && render::shader_time() == 0.0f,
                   "activeSceneChanged sees the reset clock during a paused Single load");
        });
        player::load_empty_scene_for_test("Clock2", 0, [](int32_t) {
            expect(player::state.time_since_level_load() == 3 && render::shader_time() == 3.0f,
                   "the new scene's Awake and OnEnable still see the previous level clock");
        });
        player::set_active_scene_changed_observer_for_test(nullptr);
        expect(render::shader_time() == 0.0f, "the next Single load resets the clock");
    }

    // 8. Reachability for Light.cookie, Font (material/texture), and RenderSettings (skybox/spot_cookie)
    //    across still_referenced_scene_objects() (UnloadScene) and unload_unused_assets(), plus parity between
    //    for_each_native_ref() and source_ref_mask().
    {
        auto* light_cookie = new render::Texture2D();
        auto* font_mat = new render::Material();
        auto* font_tex = new render::Texture2D();
        auto* skybox_mat = new render::Material();
        auto* spot_cookie = new render::Texture2D();
        auto* unreferenced = new render::Texture2D();
        std::vector<Object*> doomed = {light_cookie, font_mat, font_tex, skybox_mat, spot_cookie, unreferenced};

        auto* light_go = new GameObject();
        auto* light = new render::Light();
        light->cookie_id = light_cookie->instance_id;
        light_go->add_component(light);

        auto* font = new text::Font();
        font->set_material(font_mat);
        font->set_texture_for_test(font_tex);

        auto* rs = new render::RenderSettings();
        rs->skybox_id = skybox_mat->instance_id;
        rs->spot_cookie_id = spot_cookie->instance_id;

        // Parity check: every ClassID handled by for_each_native_ref() has a non-empty source_ref_mask() even when
        // component=false, and source_ref_mask(o) covers every emitted reference on concrete objects.
        const std::vector<ClassID> ref_classes = player::native_ref_source_classes_for_test();
        bool all_have_mask = !ref_classes.empty();
        for (ClassID id : ref_classes) {
            if (player::source_ref_mask_for_test(id, false) == 0) all_have_mask = false;
        }
        expect(all_have_mask, "every ClassID in for_each_native_ref() has a non-zero source_ref_mask()");
        expect(player::verify_native_ref_mask_for_test(light) && player::verify_native_ref_mask_for_test(font) &&
                   player::verify_native_ref_mask_for_test(rs) && player::verify_native_ref_mask_for_test(light_go),
               "source_ref_mask() covers every target emitted by for_each_native_ref() for Light/Font/RenderSettings");

        // UnloadScene reachability (still_referenced_scene_objects).
        const std::unordered_set<Object*> kept = player::still_referenced_scene_objects(doomed);
        expect(kept.count(light_cookie) == 1, "still_referenced_scene_objects keeps Light.cookie");
        expect(kept.count(font_mat) == 1 && kept.count(font_tex) == 1,
               "still_referenced_scene_objects keeps Font material and texture");
        expect(kept.count(skybox_mat) == 1 && kept.count(spot_cookie) == 1,
               "still_referenced_scene_objects keeps RenderSettings skybox and spot cookie");
        expect(kept.count(unreferenced) == 0, "still_referenced_scene_objects does not keep unreferenced texture");

        // UnloadUnusedAssets reachability: persistent assets held by live Light, Font, and RenderSettings survive.
        for (Object* o : doomed) o->persistent_asset = true;
        font->hide_flags |= 32u;  // root the Font itself; its material/texture are unloadable candidates
        rs->hide_flags |= 32u;    // root RenderSettings; its skybox/spot_cookie are unloadable candidates
        const int32_t light_cookie_id = light_cookie->instance_id;
        const int32_t font_mat_id = font_mat->instance_id;
        const int32_t font_tex_id = font_tex->instance_id;
        const int32_t skybox_mat_id = skybox_mat->instance_id;
        const int32_t spot_cookie_id = spot_cookie->instance_id;
        const int32_t unreferenced_id = unreferenced->instance_id;

        player::unload_unused_assets("test-light-font-rendersettings");
        expect(find_object(light_cookie_id) == light_cookie, "UnloadUnusedAssets keeps Light.cookie");
        expect(find_object(font_mat_id) == font_mat && find_object(font_tex_id) == font_tex,
               "UnloadUnusedAssets keeps Font material and texture");
        expect(find_object(skybox_mat_id) == skybox_mat && find_object(spot_cookie_id) == spot_cookie,
               "UnloadUnusedAssets keeps RenderSettings skybox and spot cookie");
        expect(find_object(unreferenced_id) == nullptr, "UnloadUnusedAssets frees unreferenced texture");

        retire_object(light);
        retire_object(light_go);
        retire_object(font);
        retire_object(rs);
        retire_object(light_cookie);
        retire_object(font_mat);
        retire_object(font_tex);
        retire_object(skybox_mat);
        retire_object(spot_cookie);
        flush_graveyard();
    }

    // 9. Unloading and sceneUnloaded-reported scenes must be rejected by set_active_scene, move_game_object_to_scene,
    //    CanSetAsActiveScene_Injected, and queue_unload_scene_async.
    {
        using CanSetActiveFn = bool (*)(int32_t*);
        auto* can_set_active = reinterpret_cast<CanSetActiveFn>(icalls::registered_for_test(
            "UnityEngine.SceneManagement.SceneManager::CanSetAsActiveScene_Injected(UnityEngine.SceneManagement.Scene&)"));
        expect(can_set_active != nullptr, "CanSetAsActiveScene_Injected icall is registered");

        const int32_t keep_scene = player::add_empty_scene_for_test("KeepScene");
        const int32_t dying_scene = player::add_empty_scene_for_test("DyingScene");
        expect(player::set_active_scene(keep_scene), "KeepScene becomes active");

        auto* survivor = new GameObject();
        survivor->add_component(new Transform());
        survivor->scene_handle = keep_scene;

        struct UnloadProbeContext {
            int32_t keep_scene = 0;
            int32_t dying_scene = 0;
            GameObject* survivor = nullptr;
            CanSetActiveFn can_set_active = nullptr;
            bool saw_unloading = false;
            bool unloading_ok = false;
            bool saw_scene_unloaded = false;
            bool scene_unloaded_ok = false;
        };
        static UnloadProbeContext g_probe;
        g_probe = UnloadProbeContext{keep_scene, dying_scene, survivor, can_set_active, false, false, false, false};

        struct UnloadObserverComponent final : public Component {
            UnloadObserverComponent() : Component(ClassID::Component) {}
            void on_retire() override {
                Component::on_retire();
                g_probe.saw_unloading = true;
                int32_t h = g_probe.dying_scene;
                const bool found = player::find_scene(h) != nullptr;
                const bool loaded = player::scene_is_loaded(h);
                const bool can_set = g_probe.can_set_active ? g_probe.can_set_active(&h) : true;
                const bool set_ok = player::set_active_scene(h);
                const intptr_t async_op = player::queue_unload_scene_async(h);
                player::move_game_object_to_scene(g_probe.survivor, h);
                g_probe.unloading_ok = found && !loaded && !can_set && !set_ok && async_op == 0 &&
                                       g_probe.survivor->scene_handle == g_probe.keep_scene;
            }
        };

        auto* dying_go = new GameObject();
        dying_go->add_component(new Transform());
        dying_go->add_component(new UnloadObserverComponent());
        dying_go->scene_handle = dying_scene;

        player::set_scene_unloaded_observer_for_test([](int32_t h) {
            if (h != g_probe.dying_scene) return;
            g_probe.saw_scene_unloaded = true;
            const player::SceneRecord* rec = player::find_scene(h);
            const bool loaded = player::scene_is_loaded(h);
            const bool can_set = g_probe.can_set_active ? g_probe.can_set_active(&h) : true;
            const bool set_ok = player::set_active_scene(h);
            const intptr_t async_op = player::queue_unload_scene_async(h);
            player::move_game_object_to_scene(g_probe.survivor, h);
            g_probe.scene_unloaded_ok = rec != nullptr && !rec->loaded && !loaded && !can_set && !set_ok &&
                                        async_op == 0 && g_probe.survivor->scene_handle == g_probe.keep_scene;
        });

        expect(player::unload_scene_runtime(dying_scene), "unloading DyingScene succeeds");
        player::set_scene_unloaded_observer_for_test(nullptr);
        expect(g_probe.saw_unloading && g_probe.unloading_ok,
               "while unloading: scene_is_loaded/CanSetAsActiveScene/set_active_scene/move/unload_async all reject DyingScene");
        expect(g_probe.saw_scene_unloaded && g_probe.scene_unloaded_ok,
               "inside sceneUnloaded: metadata is readable, but active/move/CanSetAsActiveScene/unload_async all reject DyingScene");

        // Sanity: moving to DontDestroyOnLoad (-1) still works, and moving to invalid handle 0 is rejected.
        player::move_game_object_to_scene(survivor, 0);
        expect(survivor->scene_handle == keep_scene, "move_game_object_to_scene(0) leaves scene_handle unchanged");
        player::move_game_object_to_scene(survivor, -1);
        expect(survivor->scene_handle == -1, "move_game_object_to_scene(-1) moves root to DontDestroyOnLoad");

        player::destroy_immediate(survivor);
        player::unload_scene_runtime(keep_scene);
        flush_graveyard();
    }

    // 10. LoadScene(Single) pre-load asset reclamation:
    //     - Switching to a different scene unloads unreferenced old-scene assets BEFORE populating
    //       the new scene (avoiding a 2x peak memory spike) while preserving DontDestroyOnLoad assets.
    //     - Reloading the same scene keeps shared assets alive during populate so they stay cached,
    //       and still unloads unreferenced assets after the load finishes.
    {
        auto* ddol_tex = new render::Texture2D();
        ddol_tex->persistent_asset = true;
        const int32_t ddol_tex_id = ddol_tex->instance_id;

        auto* ddol_go = new GameObject();
        ddol_go->add_component(new Transform());
        ddol_go->scene_handle = -1;  // DontDestroyOnLoad
        auto* ddol_light = new render::Light();
        ddol_light->cookie_id = ddol_tex_id;
        ddol_go->add_component(ddol_light);

        render::Texture2D* old_tex = nullptr;
        int32_t old_tex_id = 0;
        player::load_scene_for_test(
            "LevelA", 0,
            [&](std::vector<GameObject*>& gos, std::vector<Object*>&) {
                old_tex = new render::Texture2D();
                old_tex->persistent_asset = true;
                old_tex_id = old_tex->instance_id;
                auto* go = new GameObject();
                go->add_component(new Transform());
                auto* light = new render::Light();
                light->cookie_id = old_tex_id;
                go->add_component(light);
                gos.push_back(go);
            },
            nullptr);
        expect(old_tex != nullptr && find_object(old_tex_id) == old_tex, "LevelA holds old_tex");

        // Transition to a DIFFERENT scene (LevelA -> LevelB): old_tex must be unloaded AND old scene
        // objects flushed from the graveyard BEFORE LevelB populates.
        bool old_gone_before_fill = false;
        bool ddol_kept_before_fill = false;
        size_t diff_reload_graveyard_during_fill = 999;
        int32_t level_b_shared_id = 0;
        int32_t level_b_stale_id = 0;
        player::load_scene_for_test(
            "LevelB", 0,
            [&](std::vector<GameObject*>& gos, std::vector<Object*>&) {
                diff_reload_graveyard_during_fill = graveyard_size();
                old_gone_before_fill = (find_object(old_tex_id) == nullptr);
                ddol_kept_before_fill = (find_object(ddol_tex_id) == ddol_tex);
                auto* s_tex = new render::Texture2D();
                s_tex->persistent_asset = true;
                level_b_shared_id = s_tex->instance_id;
                auto* st_tex = new render::Texture2D();
                st_tex->persistent_asset = true;
                level_b_stale_id = st_tex->instance_id;
                auto* go = new GameObject();
                go->add_component(new Transform());
                auto* l1 = new render::Light();
                l1->cookie_id = level_b_shared_id;
                auto* l2 = new render::Light();
                l2->cookie_id = level_b_stale_id;
                go->add_component(l1);
                go->add_component(l2);
                gos.push_back(go);
            },
            nullptr);
        expect(old_gone_before_fill,
               "LoadScene(Single) to a different scene unloads old-scene assets before loading the new scene");
        expect(diff_reload_graveyard_during_fill == 0,
               "LoadScene(Single) to a different scene flushes old-scene graveyard before fill(loaded)");
        expect(ddol_kept_before_fill && find_object(ddol_tex_id) == ddol_tex,
               "LoadScene(Single) pre-load unload preserves DontDestroyOnLoad assets");

        // Reload the SAME scene (LevelB -> LevelB): old-scene retired objects MUST be flushed from
        // the graveyard BEFORE fill(loaded) allocates the new scene (preventing a 2x C-heap spike),
        // while shared persistent assets stay alive during populate and unreferenced assets still
        // unload post-load.
        bool shared_alive_during_reload = false;
        bool stale_alive_during_reload = false;
        size_t same_reload_graveyard_during_fill = 999;
        player::load_scene_for_test(
            "LevelB", 0,
            [&](std::vector<GameObject*>& gos, std::vector<Object*>&) {
                same_reload_graveyard_during_fill = graveyard_size();
                shared_alive_during_reload = (find_object(level_b_shared_id) != nullptr);
                stale_alive_during_reload = (find_object(level_b_stale_id) != nullptr);
                auto* go = new GameObject();
                go->add_component(new Transform());
                auto* l1 = new render::Light();
                l1->cookie_id = level_b_shared_id;
                go->add_component(l1);
                gos.push_back(go);
            },
            nullptr);
        expect(same_reload_graveyard_during_fill == 0,
               "LoadScene(Single) same-scene reload flushes old-scene graveyard before fill(loaded)");
        expect(shared_alive_during_reload && stale_alive_during_reload,
               "LoadScene(Single) same-scene reload keeps assets alive during populate");
        expect(find_object(level_b_shared_id) != nullptr,
               "LoadScene(Single) same-scene reload preserves re-bound shared asset");
        expect(find_object(level_b_stale_id) == nullptr,
               "LoadScene(Single) same-scene reload still unloads unreferenced assets post-load");

        // Nested inside a managed dispatch (dispatch_depth > 0), LoadScene(Single) must NOT flush
        // the graveyard early during fill(loaded); safe-point flush frees the retired objects afterward.
        size_t nested_reload_graveyard_during_fill = 0;
        {
            managed::DispatchScope dispatch;
            player::load_scene_for_test(
                "LevelB", 0,
                [&](std::vector<GameObject*>& gos, std::vector<Object*>&) {
                    nested_reload_graveyard_during_fill = graveyard_size();
                    auto* go = new GameObject();
                    go->add_component(new Transform());
                    auto* l1 = new render::Light();
                    l1->cookie_id = level_b_shared_id;
                    go->add_component(l1);
                    gos.push_back(go);
                },
                nullptr);
        }
        expect(nested_reload_graveyard_during_fill > 0 && graveyard_size() > 0,
               "LoadScene(Single) inside DispatchScope defers graveyard flush until safe point");
        flush_graveyard();
        expect(graveyard_size() == 0, "safe-point flush_graveyard reclaims deferred nested-reload objects");

        player::unload_scene_runtime(player::active_scene_handle());
        player::destroy_immediate(ddol_go);
        player::unload_unused_assets("test-cleanup");
        flush_graveyard();
    }

    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
