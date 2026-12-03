// Headless tests of the player's object lifetime rules, linked against the whole runtime with no managed
// runtime loaded (managed::find_class finds nothing, so scene events reach only the test observer):
// - managed::wrapper_of / return_object / bind_wrapper refuse retired (graveyard) objects;
// - Animator::avatar is held by instance id and reads null once the avatar is retired;
// - still_referenced_scene_objects() keeps what survivors reach, transitively (a director binding's material and
//   its shader and texture, an animator's override controller, its base controller and clips, camera targets,
//   global shader textures), and never treats a doomed object (an embedded ScriptableObject, a doomed material)
//   as a root;
// - activeSceneChanged fires once per real change, old -> new, never towards handle 0.
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>

#include "core/object.h"
#include "player/player.h"
#include "render/objects.h"
#include "render/properties.h"
#include "scripting/managed.h"

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

std::vector<std::pair<int32_t, int32_t>> g_scene_events;

void on_active_scene_changed(int32_t prev, int32_t next) { g_scene_events.push_back({prev, next}); }

}  // namespace

int main() {
    using namespace radical;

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
        std::vector<Object*> doomed = {shader, tex,  mat,    lonely,     doomed_tex,  doomed_mat, rt,
                                       clip,   base, override_clip, aoc, avatar, global_tex, embedded_so, so_target};

        // Survivors.
        auto* pd = new PlayableDirector();
        pd->scene_bindings.push_back({0, mat->instance_id});
        auto* cam = new Camera();
        cam->target_texture = rt;
        auto* anim = new Animator();
        anim->controller = aoc;
        anim->set_avatar(avatar);
        const int32_t global_id = render::property_id("_SceneLifetimeTestGlobal");
        render::global_properties().set_texture(global_id, global_tex);

        const std::unordered_set<Object*> kept = player::still_referenced_scene_objects(doomed);
        auto has = [&](Object* o) { return kept.count(o) != 0; };
        expect(has(mat), "a director binding keeps the scene's material");
        expect(has(shader) && has(tex), "a kept material keeps its shader and its texture");
        expect(has(rt), "a surviving camera keeps its target texture");
        expect(has(aoc) && has(base) && has(clip) && has(override_clip),
               "an animator keeps its override controller, the base controller and every clip");
        expect(has(avatar), "an animator keeps its avatar");
        expect(has(global_tex), "a global shader texture is kept");
        expect(!has(lonely), "an unreferenced texture is reclaimed");
        expect(!has(doomed_mat) && !has(doomed_tex), "a doomed material is not a root for its texture");
        expect(!has(embedded_so) && !has(so_target), "an embedded ScriptableObject is reclaimed, and is not a root");
        expect(kept.size() == 10, "nothing else is kept");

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

    flush_graveyard();
    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
