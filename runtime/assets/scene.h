// Scenes from the data: level<N>'s GameObjects, Transforms, Cameras, AudioListeners and
// MonoBehaviours as native objects, script instances constructed and their fields read.
// No messages are sent: the player does Awake/OnEnable/Start in Unity's order.
#pragma once

#include <string>
#include <vector>

#include "assets/managed_fields.h"
#include "core/object.h"

namespace radical::assets {

struct LoadedScene {
    std::string file;                       // "level0"
    std::string path;                       // "Assets/scene.unity"
    std::vector<GameObject*> game_objects;  // file order
    std::vector<MonoBehaviour*> scripts;    // file order, then stable by script execution order
};

// Loads build scene `index`. False if it doesn't exist or doesn't parse.
bool load_scene(int index, LoadedScene& out);

// The script execution order of a MonoBehaviour loaded from data (0 otherwise).
int32_t execution_order(const MonoBehaviour* mb);

// How reading the managed fields of a MonoBehaviour loaded from data went; null for others.
const FieldReadResult* field_result(const Object* mb);

}  // namespace radical::assets
