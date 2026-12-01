// Radical's own icalls: hooks a game port's code calls (docs/game-pack.md, "Engine hooks").
//
// They aren't Unity's. A port declares them in the game's code, as Unity's own icalls are declared
// (an extern method marked [MethodImpl(MethodImplOptions.InternalCall)]), in a class of the
// `Radical` namespace, and calls them from code its passes add. The binder looks those classes up by
// name in every image (icalls.cpp, kRadicalNamespace), so a game whose code declares none is
// unaffected. IL2CPP resolves an icall by its full name at its first call, as it does Unity's.
#include <cstdint>

#include "core/platform.h"
#include "render/texture_pack.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"

using namespace radical;

namespace {

// static extern string Radical.Runtime.Target()
//
// Which host Radical is running on: "pc" on PC, "vita" on the PS Vita. Lets shared game-pack IL
// (recovered once and linked per target) distinguish the host at run time without changing
// UnityEngine.Application.platform.
RADICAL_ICALL("Radical.Runtime::Target()", Il2CppString*, radical_runtime_target, ()) {
    return il2cpp::il2cpp_string_new(platform::target());
}

// static extern int Radical.TexturePack.Preload(string group, int priority)
//
// The game's code names a texture pack group it is about to draw (texture_pack::request_preload,
// docs/texture-pack.md, "Groups the game names"). priority 0: the scene it is cutting to now; any
// other value: a scene expected later. Any thread: the request is kept, and the main thread applies it
// at its next draw from the pack or the frame's end. Returns 1 when kept, 0 if nothing will be read
// ahead, -1 if no pack is open or the pack has no such group (or `group` is null). Never waits for a read.
RADICAL_ICALL("Radical.TexturePack::Preload(System.String,System.Int32)", int32_t, radical_texture_pack_preload,
              (Il2CppString* group, int32_t priority)) {
    if (!group) return -1;
    return render::texture_pack::request_preload(
        managed::to_utf8(group),
        priority == 0 ? render::texture_pack::PreloadPriority::kNow : render::texture_pack::PreloadPriority::kLater);
}

}  // namespace
