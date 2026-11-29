// HAND-BUILT SCENE, kept for comparison only (radical --hand-scene). The player loads level0
// from the data (assets/scene.cpp); this rebuilds it from measured facts without the data.
//
// level0: three GameObjects, all active, layer 0.
//   "RenderCamera"     Transform at z=-1, Camera depth -1, ortho size 112, clear flags 4, culls all
//   "Black Background" Transform, Camera depth -2, ortho size 5, clear 2 (solid colour), cull mask 0
//   "Main Camera"      Transform at z=-1, Camera depth 0, ortho size 112, clear 2, AudioListener,
//                      MonoBehaviour com.twissgreen.unity.UnityMain (Assembly-CSharp)
// All cameras: background (0,0,0,0.0196), near 0.3, far 1000, full viewport. The data also tags
// "RenderCamera" and "Main Camera" MainCamera, which this leaves Untagged. UnityMain's serialized
// fields are three bools (_ctrl, _alt, _shift), all false, the constructor's values.
#include "core/log.h"
#include "player/player.h"
#include "scripting/managed.h"

namespace radical::player {

namespace {

Camera* add_camera(GameObject* go, float depth, float ortho_size, int32_t clear_flags, uint32_t culling_mask) {
    auto* cam = new Camera();
    cam->managed_class = managed::classes.camera;
    cam->depth = depth;
    cam->orthographic = true;
    cam->orthographic_size = ortho_size;
    cam->clear_flags = clear_flags;
    cam->culling_mask = culling_mask;
    cam->background = {0, 0, 0, 0.0196f};
    cam->near_clip = 0.3f;
    cam->far_clip = 1000;
    cam->rect = {0, 0, 1, 1};
    go->add_component(cam);
    return cam;
}

}  // namespace

std::vector<GameObject*> build_level0_by_hand() {
    std::vector<GameObject*> scene;

    GameObject* render_camera = create_game_object("RenderCamera");
    render_camera->transform()->local_position = {0, 0, -1};
    // "Cull all": every layer bit set.
    add_camera(render_camera, -1, 112, 4, 0xffffffffu);
    scene.push_back(render_camera);

    GameObject* background = create_game_object("Black Background");
    add_camera(background, -2, 5, 2, 0);
    scene.push_back(background);

    GameObject* main_camera = create_game_object("Main Camera");
    main_camera->transform()->local_position = {0, 0, -1};
    // Tag not in the measured facts; left Untagged until the loader provides it.
    add_camera(main_camera, 0, 112, 2, 0xffffffffu);
    if (Il2CppClass* listener = managed::classes.audio_listener) {
        auto* al = new Behaviour(ClassID::AudioListener);
        al->managed_class = listener;
        main_camera->add_component(al);
    }
    Il2CppClass* unity_main = managed::find_class("Assembly-CSharp.dll", "com.twissgreen.unity", "UnityMain");
    if (!unity_main) {
        RERROR("scene", "com.twissgreen.unity.UnityMain not found in Assembly-CSharp");
    } else {
        create_script(main_camera, unity_main);
    }
    scene.push_back(main_camera);

    RLOG("scene", "level0 built by hand: %zu GameObjects", scene.size());
    return scene;
}

}  // namespace radical::player
