// Renderer visibility as Unity has it: Renderer.isVisible and OnBecameVisible / OnBecameInvisible, from the cameras'
// culling (render_camera_scene_components), with no culling of their own.
//
// Unity's rules (the conformance probe `visibility`, recorded in Unity 6's player):
// - A renderer becomes visible while a camera culls it in: OnBecameVisible goes to the scripts on its GameObject
//   during that camera's render, and isVisible reads true from then on. Every enabled camera counts, a camera that
//   renders into a RenderTexture too; a camera whose culling mask leaves the renderer's layer out doesn't.
// - It stays visible while any camera draws it each frame. A frame in which no camera drew it makes it invisible at
//   the start of the next frame, before that frame's scripts run (OnBecameInvisible, isVisible false).
// - Disabling the renderer, deactivating its GameObject or destroying it makes it invisible at once
//   (OnBecameInvisible in that call).
// - A renderer is invisible until it has been drawn once: isVisible is false in Awake, Start and the first frame's
//   Update and LateUpdate.
// - The messages go to every script on the GameObject, enabled or not; one returning IEnumerator runs as a coroutine.
// - Not here yet: OnWillRenderObject (per camera that draws the renderer, before it draws; the probe's `willrender`
//   case records Unity's calls).
//
// Cost: a game pays one store per drawn renderer and camera (the frame stamp) for isVisible. The visible set and the
// messages are kept only once a script class with OnBecameVisible / OnBecameInvisible has been seen, and cost what
// the drawn renderers do.
#pragma once

#include <cstdint>

namespace radical {
class GameObject;
}

namespace radical::render {

class Renderer;

enum class VisibilityMessage : uint8_t { BecameVisible, BecameInvisible };

// The player's side: sends `message` to the scripts on `go` (render can't run scripts itself).
using VisibilityMessageHook = void (*)(GameObject* go, VisibilityMessage message);
void set_visibility_message_hook(VisibilityMessageHook hook);

// A script class with OnBecameVisible or OnBecameInvisible exists: the visible set and its messages are kept from now
// on.
void visibility_track_became_messages();

// Renderer.isVisible.
bool renderer_is_visible(const Renderer* r);

// The render loop's side (renderer.cpp): a frame's rendering begins and ends; a camera's scene has been drawn.
void visibility_begin_frame();
void visibility_end_frame();
void visibility_after_camera();

// The player's side: the start of a frame, before its scripts (renderers no camera drew last frame turn invisible).
void visibility_frame_start();

// A renderer is disabled, its GameObject deactivated or it is being destroyed: invisible at once. `go`'s renderers
// for a GameObject.
void visibility_renderer_off(Renderer* r);
void visibility_game_object_off(GameObject* go);
// A renderer's memory goes: forget it without messages.
void visibility_forget(Renderer* r);

namespace detail {
struct VisibilityState {
    uint32_t frame = 0;           // the frame's rendering under way, or the last one
    bool track = false;           // visible set and OnBecameVisible/Invisible kept
};
extern VisibilityState g_visibility;
void visibility_entered(Renderer* r);
}  // namespace detail

}  // namespace radical::render
