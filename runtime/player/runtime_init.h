// [RuntimeInitializeOnLoadMethod]: the static methods a build lists in <Data>/RuntimeInitializeOnLoads.json, called
// by load type in Unity's order: SubsystemRegistration (4), AfterAssembliesLoaded (2) and BeforeSplashScreen (3) at
// engine start (player::engine_managed_init), BeforeSceneLoad (1) once the first scene's objects exist but before
// their Awake, AfterSceneLoad (0) after the first scene's Awake/OnEnable and sceneLoaded, before Start.
//
// The file lists every method the editor found, including those of assemblies a recovered build left out (a game
// pack's dn2cpp build keeps only what it roots): a method whose class or method isn't in this build is skipped and
// counted. Within a load type, Unity's own classes (isUnityClass) run first, then the game's, each in file order.
#pragma once

#include <string>

namespace radical::runtime_init {

enum LoadType {
    AfterSceneLoad = 0,
    BeforeSceneLoad = 1,
    AfterAssembliesLoaded = 2,
    BeforeSplashScreen = 3,
    SubsystemRegistration = 4,
};

// Reads <data_dir>/RuntimeInitializeOnLoads.json (once; a missing file means no methods).
void load(const std::string& data_dir);
// Calls the methods of one load type. Each load type runs once per process.
void run(LoadType type);

// TEST-ONLY: the methods parsed from `json`, as "<loadTypes> <unity 0|1> <assembly> <namespace> <class> <method>",
// in the order run() would call them, load types in Unity's order. False if the JSON is malformed.
bool parse_for_test(const std::string& json, std::string* out);

}  // namespace radical::runtime_init
