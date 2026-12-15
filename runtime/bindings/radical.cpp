// Radical's own icalls: hooks a game port's code calls (docs/game-pack.md, "Engine hooks").
//
// They aren't Unity's. A port declares them in the game's code, as Unity's own icalls are declared
// (an extern method marked [MethodImpl(MethodImplOptions.InternalCall)]), in a class of the
// `Radical` namespace, and calls them from code its passes add. The binder looks those classes up by
// name in every image (icalls.cpp, kRadicalNamespace), so a game whose code declares none is
// unaffected. IL2CPP resolves an icall by its full name at its first call, as it does Unity's.
#include <cstdint>

#include "assets/asset_objects.h"
#include "core/object.h"
#include "core/platform.h"
#include "core/trophy.h"
#include "input/input.h"
#include "render/camera.h"
#include "render/objects.h"
#include "render/renderer.h"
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

// static extern bool Radical.Trophy.Unlock(int trophyId)
//
// Requests unlocking a native platform trophy (0..127). Thread-safe and deduplicated; returns
// true if accepted or already unlocked while active/pending, false if disabled or out of range.
RADICAL_ICALL("Radical.Trophy::Unlock(System.Int32)", bool, radical_trophy_unlock, (int32_t id)) {
    return trophy::unlock(id);
}

// static extern bool Radical.Trophy.Available()
//
// True iff native trophy support is initialized and active on PS Vita (or RADICAL_TROPHIES_TEST=1 on PC).
RADICAL_ICALL("Radical.Trophy::Available()", bool, radical_trophy_available, ()) {
    return trophy::available();
}

// static extern bool Radical.Input.BackTouchSupported()
//
// True when the host exposes a PS Vita rear touch panel (SCE_TOUCH_PORT_BACK), or when an input
// script drives `backtouch` events on PC.
RADICAL_ICALL("Radical.Input::BackTouchSupported()", bool, radical_input_back_touch_supported, ()) {
    return input::back_touch_supported();
}

// static extern int Radical.Input.BackTouchCount()
//
// Number of active or just-ended/canceled rear touch contacts latched for the current frame.
RADICAL_ICALL("Radical.Input::BackTouchCount()", int32_t, radical_input_back_touch_count, ()) {
    return input::back_touch_count();
}

// static extern bool Radical.Input.GetBackTouch(int index, out int fingerId, out float x, out float y, out int phase)
//
// Reads rear touch contact `index` for the current frame: normalized coordinates in [0, 1] with
// origin bottom-left (x=0 left, x=1 right, y=0 bottom, y=1 top) and TouchPhase
// (0=Began, 1=Moved, 2=Stationary, 3=Ended, 4=Canceled). Returns false and zeroes any non-null
// out parameters when `index` is out of range.
RADICAL_ICALL("Radical.Input::GetBackTouch(System.Int32,System.Int32&,System.Single&,System.Single&,System.Int32&)",
              bool, radical_input_get_back_touch,
              (int32_t index, int32_t* finger_id, float* x, float* y, int32_t* phase)) {
    input::Touch t{};
    if (!input::get_back_touch(index, t)) {
        if (finger_id) *finger_id = 0;
        if (x) *x = 0.0f;
        if (y) *y = 0.0f;
        if (phase) *phase = 0;
        return false;
    }
    if (finger_id) *finger_id = t.finger_id;
    if (x) *x = t.x;
    if (y) *y = t.y;
    if (phase) *phase = int32_t(t.phase);
    return true;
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

// static extern bool Radical.TexturePack.LoadImage(Texture2D tex, TextAsset asset, bool markNonReadable)
//
// Adopts `tex` as a stand-in for `asset` directly from the open texture pack without allocating or
// reading `asset.bytes` into managed memory. Returns true if `tex` was adopted; false if no pack is
// open or `asset` is not a pack source (caller falls back to ImageConversion.LoadImage(tex, asset.bytes)).
RADICAL_ICALL("Radical.TexturePack::LoadImage(UnityEngine.Texture2D,UnityEngine.TextAsset,System.Boolean)", bool,
              radical_texture_pack_load_image,
              (Il2CppObject* tex_obj, Il2CppObject* text_obj, bool mark_non_readable)) {
    if (!tex_obj || !text_obj) return false;
    auto* tex = object_cast<render::Texture2D>(managed::cached_ptr(tex_obj));
    auto* text = object_cast<TextAsset>(managed::cached_ptr(text_obj));
    if (!tex || !text) return false;
    return render::texture_pack::adopt_text_asset(tex, text, mark_non_readable);
}

namespace {
bool unpack_quad(Il2CppObject* tex_obj, Il2CppObject* mat_obj, Il2CppArray* coords_arr, int32_t color_prop,
                 int32_t vec_prop, size_t min_len, render::QuadPush& out, const float*& raw) {
    if (!mat_obj || !coords_arr) return false;
    if (il2cpp::il2cpp_array_length(coords_arr) < min_len) return false;
    auto* mat = object_cast<render::Material>(managed::cached_ptr(mat_obj));
    if (!mat) return false;
    render::Texture* tex = tex_obj ? object_cast<render::Texture>(managed::cached_ptr(tex_obj)) : nullptr;
    raw = static_cast<const float*>(managed::array_data(coords_arr));
    if (!raw) return false;
    out.texture = tex;
    out.material = mat;
    for (int k = 0; k < 4; k++) {
        out.pos[k][0] = raw[k * 2];
        out.pos[k][1] = raw[k * 2 + 1];
        out.uv[k][0] = raw[9 + k * 2];
        out.uv[k][1] = raw[9 + k * 2 + 1];
    }
    out.z = raw[8];
    out.color_prop = color_prop;
    if (color_prop >= 0) {
        for (int k = 0; k < 4; k++) out.color[k] = raw[17 + k];
    }
    out.vec_prop = vec_prop;
    if (vec_prop >= 0) {
        for (int k = 0; k < 4; k++) out.vec[k] = raw[21 + k];
    }
    return true;
}
}  // namespace

// static extern void Radical.QuadBatch.Push(Texture tex, Material mat, float[] coords, int colorPropId, int vecPropId)
RADICAL_ICALL("Radical.QuadBatch::Push(UnityEngine.Texture,UnityEngine.Material,System.Single[],System.Int32,System.Int32)",
              void, radical_quad_batch_push,
              (Il2CppObject* tex_obj, Il2CppObject* mat_obj, Il2CppArray* coords, int32_t color_prop, int32_t vec_prop)) {
    render::QuadPush q;
    const float* raw = nullptr;
    if (!unpack_quad(tex_obj, mat_obj, coords, color_prop, vec_prop, 25, q, raw)) return;
    render::quad_batch_push(q);
}

// static extern void Radical.QuadBatch.DrawNow(RenderTexture target, Texture tex, Material mat, float[] coords, int colorPropId, int vecPropId)
RADICAL_ICALL("Radical.QuadBatch::DrawNow(UnityEngine.RenderTexture,UnityEngine.Texture,UnityEngine.Material,System.Single[],System.Int32,System.Int32)",
              void, radical_quad_batch_draw_now,
              (Il2CppObject* target_obj, Il2CppObject* tex_obj, Il2CppObject* mat_obj, Il2CppArray* coords,
               int32_t color_prop, int32_t vec_prop)) {
    if (!target_obj) return;
    auto* rt = object_cast<render::RenderTexture>(managed::cached_ptr(target_obj));
    if (!rt) return;
    render::QuadPush q;
    const float* raw = nullptr;
    if (!unpack_quad(tex_obj, mat_obj, coords, color_prop, vec_prop, 27, q, raw)) return;
    render::quad_batch_draw_now(rt, raw[25], raw[26], q);
}

// static extern void Radical.QuadBatch.Flush(Camera camera)
RADICAL_ICALL("Radical.QuadBatch::Flush(UnityEngine.Camera)", void, radical_quad_batch_flush, (Il2CppObject* cam_obj)) {
    auto* cam = cam_obj ? object_cast<Camera>(managed::cached_ptr(cam_obj)) : nullptr;
    render::quad_batch_flush(cam);
}

// static extern void Radical.QuadBatch.Discard()
RADICAL_ICALL("Radical.QuadBatch::Discard()", void, radical_quad_batch_discard, ()) { render::quad_batch_discard(); }

}  // namespace
