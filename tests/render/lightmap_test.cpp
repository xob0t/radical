// Lightmaps without a device or managed runtime. Exercise Unity 2020's direct Renderer
// methods, the per-draw snapshot and the player's real scene and asset lifetime paths.
#include <cstdio>
#include <cstdlib>

#include "player/player.h"
#include "render/lightmap.h"
#include "render/sprite.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "test_runner.h"

namespace {
using namespace radical;
using namespace radical::render;

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

template <typename F>
F binding(const char* name) {
    void* fn = icalls::registered_for_test(name);
    if (!fn) {
        std::printf("Missing %s\n", name);
        std::exit(1);
    }
    return reinterpret_cast<F>(fn);
}

void renderer_bindings() {
    auto get_index = binding<int32_t (*)(Il2CppObject*, int32_t)>(
        "UnityEngine.Renderer::GetLightmapIndex(UnityEngineInternal.LightmapType)");
    auto set_index = binding<void (*)(Il2CppObject*, int32_t, int32_t)>(
        "UnityEngine.Renderer::SetLightmapIndex(System.Int32,UnityEngineInternal.LightmapType)");
    auto get_st = binding<void (*)(Il2CppObject*, int32_t, Vector4*)>(
        "UnityEngine.Renderer::GetLightmapST_Injected(UnityEngineInternal.LightmapType,UnityEngine.Vector4&)");
    auto set_st = binding<void (*)(Il2CppObject*, const Vector4*, int32_t)>(
        "UnityEngine.Renderer::SetLightmapST_Injected(UnityEngine.Vector4&,UnityEngineInternal.LightmapType)");

    MeshRenderer r;
    intptr_t ptr = 0;
    auto* self = reinterpret_cast<Il2CppObject*>(&ptr);
    managed::set_cached_ptr(self, &r);
    check(!baked_lightmap(nullptr).color && !baked_lightmap(&r).color, "no renderer or no index");
    check(get_index(self, 0) == -1 && !r.rare_, "unassigned by default, no allocation");
    set_index(self, 65535, 0);
    check(get_index(self, 0) == -1 && !r.rare_, "serialized unassigned sentinel");
    set_index(self, 65534, 0);
    check(get_index(self, 0) == 65534 && !baked_lightmap(&r).color, "reserved baked index");
    set_index(self, 1, 0);
    set_index(self, 7, 1);
    const Vector4 st{0.5f, 0.25f, -0.25f, 0.75f};
    set_st(self, &st, 0);
    Vector4 out{};
    get_st(self, 1, &out);
    check(get_index(self, 1) == 7 && out.x == 1 && out.y == 1 && out.z == 0 && out.w == 0, "independent realtime ST");
    get_st(self, 0, &out);
    check(get_index(self, 0) == 1 && out.z == st.z && out.w == st.w, "direct baked index and ST");

    Texture2D color, mask;
    auto* dir = new Texture2D();
    set_lightmaps_mode(1);
    set_lightmaps({{}});
    check(!baked_lightmap(&r).color, "out of range");
    set_lightmaps({{}, {color.instance_id, dir->instance_id, mask.instance_id}});
    r.batch_count = 2;
    auto map = baked_lightmap(&r);
    check(map.color == &color && map.direction == dir && map.shadow_mask == &mask && map.mode == 1,
          "all three texture references and mode");
    check(map.scale_offset.x == st.x && map.scale_offset.y == st.y && map.scale_offset.z == st.z &&
              map.scale_offset.w == st.w, "static batch keeps authored ST");
    MeshRenderer copy;
    copy_renderer_fields(&r, &copy);
    check(baked_lightmap(&copy).color == &color && copy.lightmap(true).index == 7, "clone retains lightmap state");
    retire_object(dir);
    check(!baked_lightmap(&r).direction, "retired texture is unavailable before graveyard flush");
    flush_graveyard();
    check(!baked_lightmap(&r).direction && baked_lightmap(&r).color == &color, "empty direction after flush");
    reset_lightmaps();
}

void lifetime() {
    auto* color = new Texture2D();
    auto* dir = new Texture2D();
    auto* mask = new Texture2D();
    int32_t id = color->instance_id;
    set_lightmaps({{id, dir->instance_id, mask->instance_id}});
    check(player::still_referenced_scene_objects({color, dir, mask}).size() == 3, "global lightmap texture roots");
    player::unload_unused_assets();
    check(lightmaps()[0].color() && lightmaps()[0].direction() && lightmaps()[0].shadow_mask(),
          "UnloadUnusedAssets keeps script-assigned textures");
    reset_lightmaps();
    player::unload_unused_assets();
    check(!find_object(id), "unreferenced texture released");

    set_lightmaps({{}});
    const auto empty = player::load_empty_scene_for_test("Empty", 0, nullptr);
    check(lightmaps().empty(), "single load clears script lightmaps even without baked data");
    player::unload_scene_runtime(empty);

    auto load = [](MeshRenderer*& renderer, Texture2D*& texture) {
        return player::load_scene_for_test("Baked", 1, [&](auto& objects, auto& standalone) {
            auto* go = new GameObject();
            go->add_component(new Transform());
            renderer = new MeshRenderer();
            renderer->set_lightmap({0, {0.25f, 0.5f, 0, 0}});
            go->add_component(renderer);
            objects.push_back(go);
            texture = new Texture2D();
            auto* settings = new LightmapSettings();
            settings->mode = 1;
            settings->maps.push_back({texture->instance_id});
            standalone.push_back(settings);
            standalone.push_back(texture);
        });
    };
    MeshRenderer *a = nullptr, *b = nullptr;
    Texture2D *first = nullptr, *second = nullptr;
    int32_t ha = load(a, first);
    int32_t hb = load(b, second);
    check(a->lightmap().index == 0 && b->lightmap().index == 1 && baked_lightmap(a).color == first &&
              baked_lightmap(b).color == second, "additive loads remap local indices");
    id = first->instance_id;
    player::unload_scene_runtime(ha);
    check(!find_object(id) && !lightmaps()[0].color() && baked_lightmap(b).color == second, "unload keeps other slots");
    ha = load(a, first);
    check(a->lightmap().index == 0 && lightmaps().size() == 2, "reuse vacant slot");
    check(player::merge_scenes(ha, hb) && baked_lightmap(a).color == first, "merge transfers lightmaps");
    player::unload_scene_runtime(hb);
    check(lightmaps().empty(), "unload releases merged slots");
    player::unload_unused_assets();
}

}  // namespace

RADICAL_TEST_MAIN() {
    renderer_bindings();
    lifetime();
    return failures != 0;
}
