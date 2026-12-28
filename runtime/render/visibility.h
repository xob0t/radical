// Renderer visibility as Unity has it: Renderer.isVisible and OnBecameVisible / OnBecameInvisible, from the cameras'
// culling (render_camera_scene_components), with no culling of their own.
//
// Unity's rules (the conformance probe `visibility`, recorded in Unity 6's player):
// - A renderer becomes visible while a camera culls it in. OnBecameVisible goes to the scripts on its GameObject
//   during that camera's cull, after Camera.onPreCull and before OnPreRender and the draw, and isVisible reads true
//   from then on. Every camera that renders counts: an enabled one, one that renders into a RenderTexture, one a
//   script renders with Camera.Render; a camera whose culling mask leaves the renderer's layer out doesn't.
// - The messages for one cull go out in turn. A renderer that an earlier handler disabled still gets its
//   OnBecameVisible, but doesn't become visible (isVisible false, and no OnBecameInvisible later).
// - It stays visible while any camera draws it each frame. A frame in which no camera drew it makes it invisible at
//   the start of the next frame, before that frame's FixedUpdate and Update (OnBecameInvisible, isVisible false).
// - Disabling the renderer (a script or an animation), deactivating its GameObject or destroying it makes it
//   invisible at once (OnBecameInvisible in that call). Enabled again in the same frame, the next camera that draws
//   it makes it visible again.
// - A renderer is invisible until it has been drawn once: isVisible is false in Awake, Start and the first frame's
//   Update and LateUpdate.
// - The visibility transitions go to every script on the GameObject, enabled or not. An IEnumerator runs as a coroutine.
// - OnWillRenderObject goes only to enabled scripts, once per camera cull, after OnBecameVisible and before
//   OnPreRender. Camera.current identifies that camera. A handler can change the material for this draw.
//
// Cost: nothing until the game needs it. The cull stamps the renderers it draws (one store each) only once a script
// has read isVisible or a visibility handler has been seen. Only transition listeners need the visible set, and
// only OnWillRenderObject needs a per-camera list. A game whose first isVisible read comes after unstamped frames gets
// enabled && activeInHierarchy (Radical's earlier answer) until the next frame has been drawn.
#pragma once

#include <cstdint>

namespace radical {
class GameObject;
}

namespace radical::render {

class Renderer;

enum class VisibilityMessage : uint8_t { BecameVisible, BecameInvisible, WillRenderObject };

// The player's side: sends `message` to the scripts on `go` (render can't run scripts itself).
// When `filter_by_game_object` is true, culling skips queueing GameObjects whose visibility-message
// listener cache proves they have no matching MonoBehaviour handler.
// `batch_hook` (optional) brackets each visibility_after_cull() dispatch batch (begin=true / begin=false)
// so the player can amortize phase save/restore and DispatchScope setup across all callbacks in the cull.
using VisibilityMessageHook = void (*)(GameObject* go, VisibilityMessage message);
using VisibilityBatchHook = void (*)(bool begin);
void set_visibility_message_hook(VisibilityMessageHook hook, bool filter_by_game_object = false,
                                 VisibilityBatchHook batch_hook = nullptr);

// A script class with OnBecameVisible or OnBecameInvisible exists: stamps, the visible set and its messages from now on.
void visibility_track_became_messages();
void visibility_track_will_render();

// Renderer.isVisible (the first call turns the stamps on).
bool renderer_is_visible(const Renderer* r);

// A shadow pass can require a skinned pose outside every camera frustum.
// Track that demand separately from camera visibility and its script callbacks.
void visibility_note_skin_shadow(const Renderer* r);
bool skin_shadow_visible(const Renderer* r);

// The render side (renderer.cpp): a camera is drawing (a frame's camera or Camera.Render); its cull is done, before
// OnPreRender and the draw: visibility transitions and per-camera callbacks. Returns true if a message was sent (the caller
// rechecks what it is about to draw).
void visibility_note_render();
bool visibility_after_cull();

// The player's side: the start of a frame, before its scripts (renderers no camera drew last frame turn invisible).
void visibility_frame_start();

// A renderer is disabled, its GameObject deactivated or it is being destroyed: invisible at once.
void visibility_renderer_off(Renderer* r);
void visibility_game_object_off(GameObject* go);
// Every write of Renderer::enabled or Renderer::force_rendering_off from the engine (the icalls, animation):
// keeps ActiveRendererTable membership in sync and runs the off-transition above when enabled turns off.
void set_renderer_enabled(Renderer* r, bool enabled, bool from_animator = false);
void set_renderer_force_rendering_off(Renderer* r, bool off);
// A renderer's memory goes: forget it without messages.
void visibility_forget(Renderer* r);
// Counts renderers turned off (disabled, deactivated, destroyed) since start-up: a cull's list is rechecked after
// scripts ran only when it moved.
uint64_t visibility_off_events();

namespace detail {
struct VisibilityState {
    uint32_t frame = 1;           // the player's frame, as visibility counts it (0 is "never drawn")
    bool stamp = false;           // the cull stamps what it draws
    bool track = false;           // visible set and OnBecameVisible/Invisible kept
    bool will_render = false;     // collect OnWillRenderObject for this camera
    bool filter_by_go = false;    // skip GameObjects proven to have no matching MonoBehaviour listener
};
extern VisibilityState g_visibility;
void visibility_entered(Renderer* r);
void visibility_will_render(Renderer* r);
}  // namespace detail

}  // namespace radical::render
