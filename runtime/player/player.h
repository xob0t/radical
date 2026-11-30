// The player: scene objects, script messages, the frame loop and the run report.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/object.h"
#include "scripting/il2cpp_api.h"

namespace radical::player {

struct Options {
    int frames = 0;  // frames to run; 0: no limit (until the game quits or the window is closed)
    // Unity quits at the end of the frame in which Application.Quit was called. With this set
    // the spike keeps running instead, to see what the frame loop would call next.
    bool ignore_quit = false;
    // Build level0 by hand (scene_level0.cpp) instead of loading it from the data, for comparison.
    bool hand_built_scene = false;
    // Test mode: run the named probes (probe.cpp) after the scene is created, instead of the game.
    std::string probe;
    std::string game_dir;        // the folder with GameAssembly.dll
    std::string data_dir;        // <game>/<name>_Data
    std::string work_dir;        // --work
    std::string sandbox_dir;     // <work>/sandbox: persistentDataPath, PlayerPrefs and the temp cache
    std::string report_path;
};

// What Unity's player runs in managed code after il2cpp_init and before the first scene
// (ClassLibraryInitializer.Init, UnitySynchronizationContext). Every host calls it once, after
// icalls::bind_all and with the State paths set.
void engine_managed_init();

// Engine state the bindings read and write.
struct State {
    // Time (timing.h): real frame times, or a fixed step with RADICAL_FIXED_DT.
    int32_t frame_count = 0;
    double time = 0;
    double unscaled_time = 0;
    double fixed_time = 0;
    float delta_time = 0;
    float unscaled_delta_time = 0;
    float fixed_delta_time = 0.02f;  // TimeManager default; level/project data not loaded
    float time_scale = 1;
    float maximum_delta_time = 1.0f / 3.0f;
    bool in_fixed_update = false;
    int32_t fixed_steps = 0;  // FixedUpdate steps run so far
    double realtime_since_startup() const;

    // Application, Screen, QualitySettings.
    // Application.platform, as UnityEngine.RuntimePlatform. The PC host runs a Windows build's code (WindowsPlayer, 2);
    // the Vita host takes the value the game pack chose (its vita.platform, in radical-game.txt), since the game's
    // code was written for the players it shipped on and branches on this.
    int32_t platform = 2;
    int32_t target_frame_rate = -1;
    int32_t vsync_count = 1;
    int32_t active_color_space = 0;  // ColorSpace: 0 Gamma, 1 Linear (PlayerSettings)
    std::string company_name;        // PlayerSettings
    std::string product_name;
    int32_t screen_width = 960;
    int32_t screen_height = 544;
    bool full_screen = false;
    bool cursor_visible = true;
    bool quit_requested = false;
    int32_t quit_code = 0;
    std::string quit_stack;

    std::string data_path;               // Unity style, forward slashes
    std::string persistent_data_path;    // <sandbox>/<company>/<product>, Unity's rule inside the sandbox
    std::string prefs_path;              // the PlayerPrefs file, in the sandbox
    std::string temporary_cache_path;
    std::string streaming_assets_path;
};
extern State state;

// Creates a GameObject with a Transform. When `managed` is given (new GameObject(...) in
// script code), binds it as the wrapper; otherwise a wrapper is made on demand.
GameObject* create_game_object(const std::string& name, Il2CppObject* managed = nullptr);

// AddComponent: scripts get a constructed wrapper and Awake/OnEnable now, Start before
// the next frame's updates. Engine components we model are created natively; others become
// Placeholders. Returns null if `klass` is not a Component.
Component* add_component(GameObject* go, Il2CppClass* klass);

// Native components of engine classes modelled outside the player (AudioSource, ...), by the
// managed class's full name: AddComponent makes them with `make` instead of a Placeholder.
using ComponentMaker = Component* (*)();
void register_component_maker(const char* class_full_name, ComponentMaker make);

// First component of `go` whose managed class is `klass` or derives from it.
Component* get_component(GameObject* go, Il2CppClass* klass);

std::vector<Camera*> cameras();

// GameObject.activeInHierarchy.
bool active_in_hierarchy(const GameObject* go);

// Copies the project settings of the open game data (assets/settings.h) into `state`.
void apply_settings();

// Runs test probes by name ("all", or a comma-separated list; see probe.cpp). Returns the
// process exit code: 0 when every check passed.
int run_probes(const std::string& names);

// PlayerPrefs (bindings/prefs.cpp): write pending changes; forget the in-memory copy and read the file again.
void save_player_prefs();
void reload_player_prefs();

// The swap interval for presents (timing.h): vSyncCount, or 0 when the frame loop paces itself.
int present_interval();

// Runs the spike: the hand-built level0, Awake/OnEnable/Start, then `frames` frames.
int run(const Options& options);

// Hand-built level0 (scene_level0.cpp). Stands in for the serialized-file loader: returns the
// scene's GameObjects with their components, scripts created but not yet awoken.
std::vector<GameObject*> build_level0_by_hand();

// Creates the native MonoBehaviour and its constructed managed wrapper. No messages.
MonoBehaviour* create_script(GameObject* go, Il2CppClass* script_class);

}  // namespace radical::player
