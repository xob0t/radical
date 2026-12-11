// GameObject.activeInHierarchy for the player's callers, kept inline (renderers and physics call it per object) and
// out of player/player.h, which needs only the object model's names (core/object_fwd.h).
#pragma once

#include "core/object.h"

namespace radical::player {

// GameObject.activeInHierarchy (cached on GameObject and maintained eagerly on SetActive / SetParent / unlink).
inline bool active_in_hierarchy(const GameObject* go) { return go && go->active_in_hierarchy(); }
// GameObject.activeInHierarchy as a script reads it: never for an asset's GameObject (a prefab asset), whose own
// activeSelf may be true (asset-object conformance probe).
inline bool active_in_hierarchy_for_scripts(const GameObject* go) {
    return go && !go->persistent_asset && go->active_in_hierarchy();
}

}  // namespace radical::player
