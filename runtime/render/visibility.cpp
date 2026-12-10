// Renderer visibility from the cameras' culling: visibility.h.
#include "render/visibility.h"

#include <vector>

#include "core/object.h"
#include "player/player.h"
#include "render/sprite.h"

namespace radical::render {

namespace detail {
VisibilityState g_visibility;
}  // namespace detail

namespace {

using detail::g_visibility;

VisibilityMessageHook g_hook = nullptr;
// The frame whose rendering last ended (1 before the first: nothing has been drawn, so nothing is visible).
uint32_t g_last_complete = 1;
// The frame the visible set was last checked after (visibility_frame_start).
uint32_t g_last_checked = 0;
// Renderers in the visible set (Renderer::visible_slot is the index).
std::vector<Renderer*> g_visible;
// Renderers culled in this frame that weren't in the set: they join it once their camera is drawn.
std::vector<Renderer*> g_entered;
std::vector<int32_t> g_scratch_ids;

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

bool live(const Renderer* r) {
    return r && !r->is_destroyed() && !r->destroying && r->game_object && !r->game_object->is_destroyed();
}

// Sends `message` to the GameObjects in g_scratch_ids (taken first: the scripts may destroy anything).
void send_to_collected(VisibilityMessage message) {
    if (g_scratch_ids.empty()) return;
    std::vector<int32_t> ids;
    ids.swap(g_scratch_ids);
    if (g_hook)
        for (int32_t id : ids) {
            Object* o = find_object(id);
            if (o && o->class_id == ClassID::GameObject && !o->is_destroyed())
                g_hook(static_cast<GameObject*>(o), message);
        }
    ids.clear();
    if (g_scratch_ids.empty()) g_scratch_ids.swap(ids);  // keep the capacity
}

void on_activity_changed(GameObject* go) {
    if (go && !go->active_in_hierarchy()) visibility_game_object_off(go);
}

}  // namespace

void set_visibility_message_hook(VisibilityMessageHook hook) { g_hook = hook; }

void visibility_track_became_messages() {
    if (g_visibility.track) return;
    g_visibility.track = true;
    add_game_object_activity_hook(on_activity_changed);
}

bool renderer_is_visible(const Renderer* r) {
    // Drawn in the last frame's rendering, or already in this one's. Disabled or inactive: invisible at once.
    return r && r->seen_frame != 0 && r->seen_frame >= g_last_complete && r->enabled && !r->destroying &&
           r->game_object && player::active_in_hierarchy(r->game_object);
}

void detail::visibility_entered(Renderer* r) { g_entered.push_back(r); }

void visibility_begin_frame() {
    ++g_visibility.frame;
    if (g_visibility.frame == 0) g_visibility.frame = 1;  // wrapped: 0 means "never drawn"
}

void visibility_end_frame() {
    g_last_complete = g_visibility.frame;
    g_entered.clear();
}

void visibility_after_camera() {
    if (g_entered.empty()) return;
    // Into the set now (isVisible already reads true from the frame stamp), then their messages.
    for (Renderer* r : g_entered) {
        if (!live(r) || r->visible_slot >= 0) continue;
        set_add(r);
        g_scratch_ids.push_back(r->game_object->instance_id);
    }
    g_entered.clear();
    send_to_collected(VisibilityMessage::BecameVisible);
}

void visibility_frame_start() {
    if (!g_visibility.track || g_last_checked == g_last_complete) return;  // nothing drawn since the last check
    g_last_checked = g_last_complete;
    for (size_t i = g_visible.size(); i-- > 0;) {
        Renderer* r = g_visible[i];
        if (r->seen_frame == g_last_complete && renderer_is_visible(r)) continue;
        set_remove(r);
        if (r->game_object) g_scratch_ids.push_back(r->game_object->instance_id);
    }
    send_to_collected(VisibilityMessage::BecameInvisible);
}

void visibility_renderer_off(Renderer* r) {
    if (!r || r->visible_slot < 0) return;
    set_remove(r);
    if (r->game_object) {
        g_scratch_ids.push_back(r->game_object->instance_id);
        send_to_collected(VisibilityMessage::BecameInvisible);
    }
}

void visibility_game_object_off(GameObject* go) {
    if (!go || g_visible.empty()) return;
    bool any = false;
    for (Component* c : go->components) {
        auto* r = dynamic_cast<Renderer*>(c);
        if (!r || r->visible_slot < 0) continue;
        set_remove(r);
        any = true;
    }
    if (!any) return;
    g_scratch_ids.push_back(go->instance_id);
    send_to_collected(VisibilityMessage::BecameInvisible);
}

void visibility_forget(Renderer* r) {
    if (!r) return;
    set_remove(r);
    for (Renderer*& e : g_entered)
        if (e == r) e = nullptr;
}

}  // namespace radical::render
