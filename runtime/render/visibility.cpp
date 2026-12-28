// Renderer visibility from the cameras' culling: visibility.h.
#include "render/visibility.h"

#include <unordered_map>
#include <vector>

#include "core/object.h"
#include "player/active.h"
#include "player/player.h"
#include "render/sprite.h"

namespace radical::render {

namespace detail {
VisibilityState g_visibility;
}  // namespace detail

namespace {

using detail::g_visibility;

VisibilityMessageHook g_hook = nullptr;
VisibilityBatchHook g_batch_hook = nullptr;
// The last frame in which a camera rendered (0: none yet). isVisible is "drawn in that frame or in this one".
uint32_t g_last_rendered = 0;
// A camera rendered in this frame; one has ever rendered.
bool g_rendered = false;
bool g_ever_rendered = false;
// Stamps were turned on after frames had been drawn without them: isVisible answers enabled && activeInHierarchy
// until a frame from this one on has been drawn with them.
uint32_t g_stamps_valid_from = 0;
// Renderers in the visible set (Renderer::visible_slot is the index).
std::vector<Renderer*> g_visible;
std::unordered_map<const Renderer*, uint32_t> g_skin_shadows;
// Renderers a cull took in that weren't in the set: they join it, with their messages, once that cull is over.
std::vector<Renderer*> g_entered;
std::vector<int32_t> g_will_render;
std::vector<int32_t> g_scratch_ids;
uint64_t g_off_events = 0;

void set_add(Renderer* r) {
    if (r->visible_slot >= 0) return;
    r->visible_slot = int32_t(g_visible.size());
    g_visible.push_back(r);
}

void set_remove(Renderer* r) {
    if (r->visible_slot < 0) return;
    const size_t i = size_t(r->visible_slot);
    Renderer* last = g_visible.back();
    g_visible[i] = last;
    last->visible_slot = int32_t(i);
    g_visible.pop_back();
    r->visible_slot = -1;
}

bool renderer_on(const Renderer* r) {
    return r->enabled && !r->destroying && !r->is_destroyed() && r->game_object && !r->game_object->destroying &&
           !r->game_object->is_destroyed() && player::active_in_hierarchy(r->game_object);
}

GameObject* live_game_object(int32_t id) {
    Object* o = find_object(id);
    return (o && o->class_id == ClassID::GameObject && !o->is_destroyed()) ? static_cast<GameObject*>(o) : nullptr;
}

// Sends `message` to the GameObjects in g_scratch_ids (taken first: the scripts may destroy anything).
void send_to_collected(VisibilityMessage message) {
    if (g_scratch_ids.empty()) return;
    std::vector<int32_t> ids;
    ids.swap(g_scratch_ids);
    if (g_hook)
        for (int32_t id : ids)
            if (GameObject* go = live_game_object(id)) g_hook(go, message);
    ids.clear();
    if (g_scratch_ids.empty()) g_scratch_ids.swap(ids);  // keep the capacity
}

void on_activity_changed(GameObject* go) {
    if (!go || go->active_in_hierarchy()) return;
    ++g_off_events;
    if (g_visibility.stamp || !g_skin_shadows.empty()) visibility_game_object_off(go);
}

void enable_stamps() {
    if (g_visibility.stamp) return;
    g_visibility.stamp = true;
    // Drawn before without stamps: this frame's draws may be partly unstamped too, so from the next frame on.
    if (g_ever_rendered) g_stamps_valid_from = g_visibility.frame + (g_rendered ? 1 : 0);
}

}  // namespace

void set_visibility_message_hook(VisibilityMessageHook hook, bool filter_by_game_object,
                                 VisibilityBatchHook batch_hook) {
    g_hook = hook;
    g_batch_hook = hook ? batch_hook : nullptr;
    g_visibility.filter_by_go = (hook != nullptr) && filter_by_game_object;
}

void visibility_track_became_messages() {
    if (g_visibility.track) return;
    g_visibility.track = true;
    enable_stamps();
}

void visibility_track_will_render() {
    g_visibility.will_render = true;
    enable_stamps();
}

bool renderer_is_visible(const Renderer* r) {
    if (!r) return false;
    if (!g_visibility.stamp) enable_stamps();
    if (g_stamps_valid_from != 0 && g_last_rendered < g_stamps_valid_from) return renderer_on(r);
    // Drawn in the last frame that rendered, or already in this one. Disabled or inactive: invisible at once.
    return r->seen_frame != 0 && r->seen_frame >= g_last_rendered && renderer_on(r);
}

void visibility_note_skin_shadow(const Renderer* r) { g_skin_shadows[r] = g_visibility.frame; }

bool skin_shadow_visible(const Renderer* r) {
    const auto it = g_skin_shadows.find(r);
    return it != g_skin_shadows.end() && (it->second == g_visibility.frame || it->second == g_last_rendered);
}

void detail::visibility_entered(Renderer* r) { g_entered.push_back(r); }

void detail::visibility_will_render(Renderer* r) {
    // Individual tiles for a renderer are consecutive in the unsorted cull.
    if (g_will_render.empty() || g_will_render.back() != r->instance_id) g_will_render.push_back(r->instance_id);
}

void visibility_note_render() {
    if (!g_ever_rendered) add_game_object_activity_hook(on_activity_changed);
    g_rendered = true;
    g_ever_rendered = true;
}

uint64_t visibility_off_events() { return g_off_events; }

bool visibility_after_cull() {
    if (g_entered.empty() && g_will_render.empty()) return false;
    // Take both lists before any script runs. A handler can destroy objects or render another camera.
    std::vector<int32_t> will_render;
    will_render.swap(g_will_render);
    std::vector<int32_t> ids;
    ids.reserve(g_entered.size());
    for (Renderer* r : g_entered)
        if (r) ids.push_back(r->instance_id);
    g_entered.clear();
    bool ran = false;
    struct BatchGuard {
        VisibilityBatchHook fn;
        explicit BatchGuard(VisibilityBatchHook f) : fn(f) {
            if (fn) fn(true);
        }
        ~BatchGuard() {
            if (fn) fn(false);
        }
    } batch_guard(g_batch_hook);
    for (int32_t id : ids) {
        Object* o = find_object(id);
        auto* r = o && !o->is_destroyed() ? fast_object_cast<Renderer>(o) : nullptr;
        if (!r || r->destroying || !r->game_object || r->game_object->is_destroyed()) continue;
        // Unity's order: in turn, each checked when its turn comes. One an earlier handler turned off still gets its
        // message but doesn't become visible (its stamp was cleared with it).
        if (r->visible_slot < 0 && r->seen_frame == g_visibility.frame && renderer_on(r)) set_add(r);
        if (g_hook) g_hook(r->game_object, VisibilityMessage::BecameVisible);
        ran = true;
    }
    for (int32_t id : will_render) {
        auto* r = fast_object_cast<Renderer>(find_object(id));
        if (!r || !renderer_on(r) || r->force_rendering_off) continue;
        if (g_hook) g_hook(r->game_object, VisibilityMessage::WillRenderObject);
        ran = true;
    }
    will_render.clear();
    if (will_render.capacity() > g_will_render.capacity()) g_will_render.swap(will_render);
    return ran;
}

void visibility_frame_start() {
    if (g_rendered) {
        g_last_rendered = g_visibility.frame;
        g_rendered = false;
        if (g_visibility.track) {
            for (size_t i = g_visible.size(); i-- > 0;) {
                if (i >= g_visible.size()) continue;
                Renderer* r = g_visible[i];
                if (r->seen_frame == g_last_rendered && renderer_on(r)) continue;
                set_remove(r);
                if (r->game_object) g_scratch_ids.push_back(r->game_object->instance_id);
            }
            send_to_collected(VisibilityMessage::BecameInvisible);
        }
    }
    if (++g_visibility.frame == 0) g_visibility.frame = 1;  // wrapped: 0 means "never drawn"
}

void visibility_renderer_off(Renderer* r) {
    if (!r) return;
    ++g_off_events;
    g_skin_shadows.erase(r);
    r->seen_frame = 0;  // drawn again in this frame, it enters again
    if (r->visible_slot < 0) return;
    set_remove(r);
    if (r->game_object) {
        g_scratch_ids.push_back(r->game_object->instance_id);
        send_to_collected(VisibilityMessage::BecameInvisible);
    }
}

void visibility_game_object_off(GameObject* go) {
    if (!go || (!g_visibility.stamp && g_skin_shadows.empty())) return;
    bool any = false;
    for (Component* c : go->components) {
        auto* r = fast_object_cast<Renderer>(c);
        if (!r) continue;
        g_skin_shadows.erase(r);
        r->seen_frame = 0;
        if (r->visible_slot < 0) continue;
        set_remove(r);
        any = true;
    }
    if (!any) return;
    g_scratch_ids.push_back(go->instance_id);
    send_to_collected(VisibilityMessage::BecameInvisible);
}

void set_renderer_enabled(Renderer* r, bool enabled, bool from_animator) {
    if (!r) return;
    const bool changed = r->enabled != enabled;
    r->enabled = enabled;
    if (changed) {
        sync_active_renderer(r);
        note_anim_target_write(r, AnimWriteDomain::RendererEnabled, from_animator);
    }
    if (!enabled) visibility_renderer_off(r);
}

void set_renderer_force_rendering_off(Renderer* r, bool off) {
    if (!r || r->force_rendering_off == off) return;
    if (off) g_skin_shadows.erase(r);
    r->force_rendering_off = off;
    sync_active_renderer(r);
}

void visibility_forget(Renderer* r) {
    if (!r) return;
    ++g_off_events;
    g_skin_shadows.erase(r);
    set_remove(r);
    for (Renderer*& e : g_entered)
        if (e == r) e = nullptr;
}

}  // namespace radical::render
