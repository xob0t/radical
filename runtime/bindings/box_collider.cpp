// BoxCollider (3D) as data: Radical has no 3D physics, but 2D games keep 3D box colliders as shapes their scripts
// read (a Post Processing volume's extent, a trigger region). Loaded from scenes and prefabs (enabled, isTrigger,
// center, size), made by AddComponent, and answered by the Collider / BoxCollider icalls that need no simulation:
// enabled, isTrigger, center, size, bounds and ClosestPoint. Raycasts and contacts aren't modelled.
#include <algorithm>
#include <cmath>
#include <cstddef>

#include "assets/assets.h"
#include "bindings/box_collider.h"
#include "core/object.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"

namespace radical {

bool box_collider_in_scene(const BoxCollider* c) {
    return c && !c->is_destroyed() && c->enabled && c->game_object && player::active_in_hierarchy(c->game_object);
}

Vector3 box_collider_closest_point(const BoxCollider* c, const Vector3& world) {
    if (!box_collider_in_scene(c)) return world;
    const Transform* t = c->game_object->transform();
    if (!t) return world;
    // In the box's own space the box is axis aligned and the scale is per axis, so clamping each axis is exact.
    const Vector3 p = t->inverse_transform_point(world);
    const Vector3 h{std::fabs(c->size.x) * 0.5f, std::fabs(c->size.y) * 0.5f, std::fabs(c->size.z) * 0.5f};
    const Vector3 q{std::clamp(p.x, c->center.x - h.x, c->center.x + h.x),
                    std::clamp(p.y, c->center.y - h.y, c->center.y + h.y),
                    std::clamp(p.z, c->center.z - h.z, c->center.z + h.z)};
    if (q.x == p.x && q.y == p.y && q.z == p.z) return world;  // inside: the point itself, as PhysX answers
    return t->transform_point(q);
}

void box_collider_bounds(const BoxCollider* c, Vector3& center, Vector3& extents) {
    center = extents = {0, 0, 0};
    if (!box_collider_in_scene(c)) return;
    const Transform* t = c->game_object->transform();
    if (!t) return;
    Vector3 lo{INFINITY, INFINITY, INFINITY}, hi{-INFINITY, -INFINITY, -INFINITY};
    for (int i = 0; i < 8; i++) {
        const Vector3 corner{c->center.x + c->size.x * ((i & 1) ? 0.5f : -0.5f),
                             c->center.y + c->size.y * ((i & 2) ? 0.5f : -0.5f),
                             c->center.z + c->size.z * ((i & 4) ? 0.5f : -0.5f)};
        const Vector3 w = t->transform_point(corner);
        lo = {std::min(lo.x, w.x), std::min(lo.y, w.y), std::min(lo.z, w.z)};
        hi = {std::max(hi.x, w.x), std::max(hi.y, w.y), std::max(hi.z, w.z)};
    }
    center = {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
    extents = {(hi.x - lo.x) * 0.5f, (hi.y - lo.y) * 0.5f, (hi.z - lo.z) * 0.5f};
}

namespace {

namespace ser = serialize;
namespace u = serialize::unity;

#define OFF(T, m) static_cast<uint32_t>(offsetof(T, m))

struct BoxData {
    u::PPtr game_object;
    bool enabled = true;
    bool is_trigger = false;
    u::Vector3 center{0, 0, 0};
    u::Vector3 size{1, 1, 1};
};
const ser::Field kBoxFields[] = {
    {"m_GameObject", ser::FieldKind::Struct, OFF(BoxData, game_object), &u::PPtr::kFields, nullptr, true},
    {"m_Enabled", ser::FieldKind::Bool, OFF(BoxData, enabled), nullptr, nullptr, true},
    {"m_IsTrigger", ser::FieldKind::Bool, OFF(BoxData, is_trigger), nullptr, nullptr, true},
    {"m_Center", ser::FieldKind::Struct, OFF(BoxData, center), &u::Vector3::kFields, nullptr, true},
    {"m_Size", ser::FieldKind::Struct, OFF(BoxData, size), &u::Vector3::kFields, nullptr, true},
};
const ser::FieldTable kBoxTable = {"BoxCollider", kBoxFields, sizeof(kBoxFields) / sizeof(kBoxFields[0])};

Object* load_box(ser::ObjectHandle h) {
    BoxData d;
    if (!assets::db().load_into(h, kBoxTable, &d)) return nullptr;
    auto* c = new BoxCollider();
    c->managed_class = assets::engine_class(int32_t(ClassID::BoxCollider));
    c->enabled = d.enabled;
    c->is_trigger = d.is_trigger;
    c->center = {d.center.x, d.center.y, d.center.z};
    c->size = {d.size.x, d.size.y, d.size.z};
    assets::adopt(h, c);
    if (!d.game_object.null()) assets::load(h.file, d.game_object);
    return c;
}

Component* make_box() { return new BoxCollider(); }

Component* clone_box(const Component* src) {
    auto* s = dynamic_cast<const BoxCollider*>(src);
    if (!s) return nullptr;
    auto* c = new BoxCollider();
    c->enabled = s->enabled;
    c->is_trigger = s->is_trigger;
    c->center = s->center;
    c->size = s->size;
    return c;
}

const bool g_registered = [] {
    assets::register_factory(ClassID::BoxCollider, load_box);
    player::register_component_maker("UnityEngine.BoxCollider", make_box, clone_box);
    return true;
}();

BoxCollider* box(intptr_t self) { return object_cast<BoxCollider>(self); }

}  // namespace

// --- Collider (any 3D collider; BoxCollider is the one modelled) ------------------------------------------------

RADICAL_ICALL("UnityEngine.Collider::get_enabled_Injected(System.IntPtr)", bool, collider_get_enabled, (intptr_t self)) {
    BoxCollider* c = box(self);
    return c && c->enabled;
}

RADICAL_ICALL("UnityEngine.Collider::set_enabled_Injected(System.IntPtr,System.Boolean)", void, collider_set_enabled,
              (intptr_t self, bool value)) {
    if (BoxCollider* c = box(self)) player::set_behaviour_enabled(c, value);
}

RADICAL_ICALL("UnityEngine.Collider::get_isTrigger_Injected(System.IntPtr)", bool, collider_get_is_trigger,
              (intptr_t self)) {
    BoxCollider* c = box(self);
    return c && c->is_trigger;
}

RADICAL_ICALL("UnityEngine.Collider::set_isTrigger_Injected(System.IntPtr,System.Boolean)", void, collider_set_is_trigger,
              (intptr_t self, bool value)) {
    if (BoxCollider* c = box(self)) c->is_trigger = value;
}

RADICAL_ICALL("UnityEngine.Collider::ClosestPoint_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Vector3&)", void,
              collider_closest_point, (intptr_t self, const Vector3* position, Vector3* ret)) {
    if (!ret) return;
    *ret = position ? *position : Vector3{0, 0, 0};
    if (BoxCollider* c = box(self); c && position) *ret = box_collider_closest_point(c, *position);
}

// Bounds: center, extents (empty for a collider out of the scene).
RADICAL_ICALL("UnityEngine.Collider::get_bounds_Injected(System.IntPtr,UnityEngine.Bounds&)", void, collider_get_bounds,
              (intptr_t self, Vector3* ret)) {
    if (!ret) return;
    box_collider_bounds(box(self), ret[0], ret[1]);
}

// --- BoxCollider ------------------------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.BoxCollider::get_center_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              box_collider_get_center, (intptr_t self, Vector3* ret)) {
    BoxCollider* c = box(self);
    if (ret) *ret = c ? c->center : Vector3{0, 0, 0};
}

RADICAL_ICALL("UnityEngine.BoxCollider::set_center_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              box_collider_set_center, (intptr_t self, const Vector3* value)) {
    if (BoxCollider* c = box(self); c && value) c->center = *value;
}

RADICAL_ICALL("UnityEngine.BoxCollider::get_size_Injected(System.IntPtr,UnityEngine.Vector3&)", void, box_collider_get_size,
              (intptr_t self, Vector3* ret)) {
    BoxCollider* c = box(self);
    if (ret) *ret = c ? c->size : Vector3{1, 1, 1};
}

RADICAL_ICALL("UnityEngine.BoxCollider::set_size_Injected(System.IntPtr,UnityEngine.Vector3&)", void, box_collider_set_size,
              (intptr_t self, const Vector3* value)) {
    if (BoxCollider* c = box(self); c && value) c->size = *value;
}

}  // namespace radical
