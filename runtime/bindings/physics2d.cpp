// UnityEngine.Physics2DModule icalls: thin adapters over runtime/physics2d. Names and signatures are Unity 6000.3's
// (UnityEngine.Physics2DModule.dll); 6000.0 spells the query icalls the same way.
//
// Marshalling, as Unity 6's bindings do it:
// - objects come in as IntPtr (m_CachedPtr) and go out as GC handles (managed::return_object);
// - Collider2D[] results arrive as the managed array itself, List<Collider2D> as the list object;
// - RaycastHit2D[] results arrive as a ManagedSpanWrapper over the array, List<RaycastHit2D> as a
//   BlittableListWrapper (written in place when it fits, else native-owned memory the managed side copies and frees),
//   and returned arrays as a BlittableArrayWrapper of native-owned memory.
#include <algorithm>
#include <cmath>
#include <cstring>

#include "bindings/direct.h"
#include "bindings/managed_list.h"
#include "bindings/marshal.h"
#include "box2d/box2d.h"
#include "core/det_math.h"
#include "core/log.h"
#include "core/unity_math.h"
#include "physics2d/physics2d.h"
#include "player/active.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

namespace radical {

namespace {

using namespace physics2d;
using bindings::BlittableListWrapper;
using bindings::Bounds;
using bindings::fill_span;
using managed::BlittableArrayWrapper;
using managed::ManagedSpanWrapper;

constexpr float kDeg = unity_math::kDeg2Rad;

// UnityEngine.RaycastHit2D.
struct RaycastHit2D {
    Vector2 centroid, point, normal;
    float distance, fraction;
    int32_t collider;  // EntityId (6000.3) or instance id (6000.0)
};
static_assert(sizeof(RaycastHit2D) == 36, "UnityEngine.RaycastHit2D layout");

struct ColliderDistance2D {
    Vector2 point_a, point_b, normal;
    float distance;
    int32_t is_valid;
};
static_assert(sizeof(ColliderDistance2D) == 32, "UnityEngine.ColliderDistance2D layout");

Collider2D* col(intptr_t p) { return object_cast<Collider2D>(p); }
Rigidbody2D* body(intptr_t p) { return object_cast<Rigidbody2D>(p); }
PlatformEffector2D* effector(intptr_t p) { return object_cast<PlatformEffector2D>(p); }
PhysicsMaterial2D* mat(intptr_t p) { return object_cast<PhysicsMaterial2D>(p); }

ContactFilter legacy_filter(const ContactFilter* f) { return f ? *f : ContactFilter{}; }

RaycastHit2D to_managed(const Hit& h) {
    return {h.centroid, h.point, h.normal, h.distance, h.fraction, h.collider ? h.collider->instance_id : 0};
}

template <class T>
void fill_array_wrapper(BlittableArrayWrapper* ret, const std::vector<T>& items) {
    bindings::fill_blittable_array(ret, items);
}

template <class T>
int32_t fill_list(BlittableListWrapper* w, const std::vector<T>& items) {
    return bindings::fill_blittable_list(w, items);
}

int32_t fill_hit_span(ManagedSpanWrapper* span, const Hit* hits, size_t count) {
    if (!span || !span->begin || span->length <= 0) return 0;
    const int32_t n = std::min<int32_t>(span->length, int32_t(count));
    auto* dst = static_cast<RaycastHit2D*>(span->begin);
    for (int32_t i = 0; i < n; i++) dst[i] = to_managed(hits[i]);
    return n;
}

void fill_hit_array(BlittableArrayWrapper* ret, const Hit* hits, size_t count) {
    if (!ret) return;
    ret->data = nullptr;
    ret->size = 0;
    ret->update_flags = bindings::BlittableUpdateFlags::kDataIsEmpty;
    if (!hits || count == 0) return;
    auto* block = static_cast<uint8_t*>(
        managed::bindings_malloc(sizeof(bindings::NativeOwnedMemory) + count * sizeof(RaycastHit2D)));
    auto* payload = reinterpret_cast<RaycastHit2D*>(block + sizeof(bindings::NativeOwnedMemory));
    for (size_t i = 0; i < count; i++) payload[i] = to_managed(hits[i]);
    reinterpret_cast<bindings::NativeOwnedMemory*>(block)->data = payload;
    ret->data = block;
    ret->size = int32_t(count);
    ret->update_flags = bindings::BlittableUpdateFlags::kDataIsNativeOwnedMemory;
}

int32_t fill_hit_list(BlittableListWrapper* w, const Hit* hits, size_t count) {
    if (!w) return 0;
    const int32_t n = int32_t(count);
    if (w->array.data && w->array.size >= n) {
        auto* dst = static_cast<RaycastHit2D*>(w->array.data);
        for (int32_t i = 0; i < n; i++) dst[i] = to_managed(hits[i]);
        w->list_size = n;
        w->array.update_flags = bindings::BlittableUpdateFlags::kSizeChanged;
        return n;
    }
    fill_hit_array(&w->array, hits, count);
    w->list_size = n;
    return n;
}

int32_t fill_hit_span(ManagedSpanWrapper* span, const SmallBuf<Hit, 32>& hits) {
    return fill_hit_span(span, hits.data(), hits.size());
}
void fill_hit_array(BlittableArrayWrapper* ret, const SmallBuf<Hit, 32>& hits) {
    fill_hit_array(ret, hits.data(), hits.size());
}
int32_t fill_hit_list(BlittableListWrapper* w, const SmallBuf<Hit, 32>& hits) {
    return fill_hit_list(w, hits.data(), hits.size());
}

std::vector<Vector2> span_points(const ManagedSpanWrapper* span) {
    std::vector<Vector2> out;
    if (span && span->begin && span->length > 0) {
        const auto* p = static_cast<const Vector2*>(span->begin);
        out.assign(p, p + span->length);
    }
    return out;
}

std::vector<Vector2> list_points(const BlittableListWrapper* w) {
    std::vector<Vector2> out;
    if (w && w->array.data && w->list_size > 0) {
        const auto* p = static_cast<const Vector2*>(w->array.data);
        out.assign(p, p + std::min(w->list_size, w->array.size));
    }
    return out;
}

std::vector<Vector2> array_points(Il2CppArray* arr) {
    std::vector<Vector2> out;
    if (!arr) return out;
    const size_t n = il2cpp::il2cpp_array_length(arr);
    if (n > 0) {
        const auto* p = static_cast<const Vector2*>(managed::array_data(arr));
        if (p) out.assign(p, p + n);
    }
    return out;
}

Il2CppArray* new_vector2_array(const std::vector<Vector2>& pts) {
    Il2CppClass* vec2_class = managed::find_class("UnityEngine", "Vector2");
    if (!vec2_class) return nullptr;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(vec2_class, pts.size());
    if (arr && !pts.empty()) std::memcpy(managed::array_data(arr), pts.data(), pts.size() * sizeof(Vector2));
    return arr;
}

Il2CppArray* new_hit_array(const SmallBuf<Hit, 32>& hits) {
    Il2CppClass* hit_class = managed::find_class("UnityEngine", "RaycastHit2D");
    if (!hit_class) return nullptr;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(hit_class, hits.size());
    if (!arr) return nullptr;
    auto* dst = static_cast<RaycastHit2D*>(managed::array_data(arr));
    for (size_t i = 0; i < hits.size(); i++) dst[i] = to_managed(hits[i]);
    return arr;
}

PhysicsMaterial2D* collider2d_shared_material(intptr_t self) {
    Collider2D* c = col(self);
    return c ? material(c->material_id) : nullptr;
}

Il2CppClass* collider2d_class() {
    static Il2CppClass* k = managed::find_class("UnityEngine", "Collider2D");
    return k;
}

// Collider2D[] results: as many as fit.
int32_t fill_collider_array(Il2CppArray* arr, Collider2D* const* items, size_t count) {
    if (!arr) return 0;
    const size_t len = il2cpp::il2cpp_array_length(arr);
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(arr));
    const size_t n = std::min(len, count);
    for (size_t i = 0; i < n; i++)
        managed::store_ref(reinterpret_cast<Il2CppObject*>(arr), &slots[i], managed::wrapper_of(items[i]));
    return int32_t(n);
}

int32_t fill_collider_array(Il2CppArray* arr, const SmallBuf<Collider2D*, 32>& items) {
    return fill_collider_array(arr, items.data(), items.size());
}

Il2CppArray* new_collider_array(Collider2D* const* items, size_t count) {
    Il2CppClass* k = collider2d_class();
    if (!k) return nullptr;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(k, count);
    if (!arr) return nullptr;
    fill_collider_array(arr, items, count);
    return arr;
}

Il2CppArray* new_collider_array(const SmallBuf<Collider2D*, 32>& items) {
    return new_collider_array(items.data(), items.size());
}

// List<Collider2D> results: the list's contents replaced, its array grown geometrically when too small.
int32_t fill_collider_list(Il2CppObject* list, Collider2D* const* items, size_t count) {
    return bindings::fill_ref_list_with(list, count, collider2d_class(),
                                        [items](size_t i) { return managed::wrapper_of(items[i]); });
}

int32_t fill_collider_list(Il2CppObject* list, const SmallBuf<Collider2D*, 32>& items) {
    return fill_collider_list(list, items.data(), items.size());
}

void attached_colliders(Rigidbody2D* rb, bool triggers, SmallBuf<Collider2D*, 32>& out, bool sort = true) {
    out.clear();
    if (!rb) return;
    prepare_query();
    if (!rb->body || !rb->game_object || rb->destroyed || rb->destroying) return;
    GameObject* root = rb->game_object;
    if (root->destroyed || root->destroying) return;
    Transform* root_t = root->transform();
    if (!root_t) return;
    const int32_t rb_id = rb->instance_id;
    // Walk rb's Transform subtree, stopping descent at any child GameObject that owns another alive Rigidbody2D
    // (matching world.cpp's find_attached()). prepare_query() has already reconciled structural changes
    // (SetParent, SetActive, component add/remove/enable).
    SmallBuf<Transform*, 32> stack;
    stack.push_back(root_t);
    while (!stack.empty()) {
        Transform* t = stack[stack.size() - 1];
        stack.truncate(stack.size() - 1);
        GameObject* go = t->game_object;
        if (!go || go->destroyed || go->destroying) continue;
        if (t != root_t) {
            bool has_own_rb = false;
            for (Component* comp : go->components) {
                if (comp && comp->class_id == ClassID::Rigidbody2D && !comp->destroyed && !comp->destroying) {
                    has_own_rb = true;
                    break;
                }
            }
            if (has_own_rb) continue;
        }
        for (Component* comp : go->components) {
            if (!comp || comp->destroyed || comp->destroying || !is_collider(comp->class_id)) continue;
            auto* c = static_cast<Collider2D*>(comp);
            if (c->attached_id == rb_id && c->host && (triggers || !c->is_trigger)) out.push_back(c);
        }
        for (Transform* ch : t->children)
            if (ch) stack.push_back(ch);
    }
    if (sort && out.size() > 1) {
        std::sort(out.begin(), out.end(),
                  [](const Collider2D* a, const Collider2D* b) { return a->creation < b->creation; });
    }
}

Vector2 rotate(Vector2 v, float a) {
    const detmath::SinCos sc = detmath::sincos(a);
    const float c = sc.c, s = sc.s;
    return {c * v.x - s * v.y, s * v.x + c * v.y};
}

float quaternion_z_angle(const Quaternion* q) {
    if (!q) return 0;
    const Vector3 x = ::radical::rotate(*q, Vector3{1, 0, 0});
    return detmath::atan2(x.y, x.x);
}

// --- Collision messages -----------------------------------------------------------------------------------------

struct Collision2DLayout {
    bool ready = false, ok = false;
    Il2CppClass* collision = nullptr;
    Il2CppClass* contact = nullptr;
    int32_t collider = -1, other_collider = -1, rigidbody = -1, other_rigidbody = -1, relative_velocity = -1;
    int32_t enabled = -1, contact_count = -1, reused_contacts = -1, legacy_contacts = -1;
    // ContactPoint2D, offsets in the unboxed value.
    int32_t cp_point = -1, cp_normal = -1, cp_rel = -1, cp_friction = -1, cp_bounciness = -1, cp_separation = -1;
    int32_t cp_normal_impulse = -1, cp_tangent_impulse = -1, cp_collider = -1, cp_other_collider = -1;
    int32_t cp_rigidbody = -1, cp_other_rigidbody = -1, cp_enabled = -1;
    size_t cp_size = 0;
};

Collision2DLayout g_collision_layout;

struct ReusedCollisionSlot {
    Il2CppClass* collision_klass = nullptr;
    Il2CppClass* contact_klass = nullptr;
    Il2CppGCHandle handle = nullptr;
    Il2CppObject* obj = nullptr;
    Il2CppArray* contacts = nullptr;
    size_t contacts_cap = 0;
};
constexpr int kMaxReusedCollisionDepth = 4;
ReusedCollisionSlot g_reused_collisions[kMaxReusedCollisionDepth];
int g_reused_collision_depth = 0;

int32_t field_offset(Il2CppClass* k, const char* name) {
    FieldInfo* f = k ? il2cpp::il2cpp_class_get_field_from_name(k, name) : nullptr;
    return f ? int32_t(il2cpp::il2cpp_field_get_offset(f)) : -1;
}

const Collision2DLayout& collision_layout() {
    Collision2DLayout& l = g_collision_layout;
    if (l.ready) return l;
    if (!il2cpp::il2cpp_domain_get) return l;
    l.ready = true;
    l.collision = managed::find_class("UnityEngine", "Collision2D");
    l.contact = managed::find_class("UnityEngine", "ContactPoint2D");
    if (l.collision) {
        l.collider = field_offset(l.collision, "m_Collider");
        l.other_collider = field_offset(l.collision, "m_OtherCollider");
        l.rigidbody = field_offset(l.collision, "m_Rigidbody");
        l.other_rigidbody = field_offset(l.collision, "m_OtherRigidbody");
        l.relative_velocity = field_offset(l.collision, "m_RelativeVelocity");
        l.enabled = field_offset(l.collision, "m_Enabled");
        l.contact_count = field_offset(l.collision, "m_ContactCount");
        l.reused_contacts = field_offset(l.collision, "m_ReusedContacts");
        l.legacy_contacts = field_offset(l.collision, "m_LegacyContacts");
    }
    if (l.contact) {
        struct F {
            int32_t* dst;
            const char* name;
        } fs[] = {{&l.cp_point, "m_Point"},
                  {&l.cp_normal, "m_Normal"},
                  {&l.cp_rel, "m_RelativeVelocity"},
                  {&l.cp_friction, "m_Friction"},
                  {&l.cp_bounciness, "m_Bounciness"},
                  {&l.cp_separation, "m_Separation"},
                  {&l.cp_normal_impulse, "m_NormalImpulse"},
                  {&l.cp_tangent_impulse, "m_TangentImpulse"},
                  {&l.cp_collider, "m_Collider"},
                  {&l.cp_other_collider, "m_OtherCollider"},
                  {&l.cp_rigidbody, "m_Rigidbody"},
                  {&l.cp_other_rigidbody, "m_OtherRigidbody"},
                  {&l.cp_enabled, "m_Enabled"}};
        // Value-type field offsets count the object header the boxed form has: m_Point, the first field, is at 0.
        const int32_t base = field_offset(l.contact, "m_Point");
        for (F& f : fs) {
            *f.dst = field_offset(l.contact, f.name);
            if (*f.dst >= 0 && base >= 0) *f.dst -= base;
        }
        l.cp_size = size_t(il2cpp::il2cpp_class_array_element_size(l.contact));
    }
    l.ok = l.collision && l.collider >= 0 && l.other_collider >= 0;
    if (l.collision && !l.ok) RWARN("physics2d", "UnityEngine.Collision2D's fields not found: collision messages get null");
    return l;
}

template <class T>
void put(uint8_t* base, int32_t off, const T& v) {
    if (off >= 0) std::memcpy(base + off, &v, sizeof v);
}

void write_contact_point_dynamic(uint8_t* dst, const ContactResult& cp, const Collision2DLayout& l) {
    std::memset(dst, 0, l.cp_size);
    put(dst, l.cp_point, cp.point);
    put(dst, l.cp_normal, cp.normal);
    put(dst, l.cp_rel, cp.relative_velocity);
    put(dst, l.cp_friction, cp.friction);
    put(dst, l.cp_bounciness, cp.bounciness);
    put(dst, l.cp_separation, cp.separation);
    put(dst, l.cp_normal_impulse, cp.normal_impulse);
    put(dst, l.cp_tangent_impulse, cp.tangent_impulse);
    put(dst, l.cp_collider, cp.collider);
    put(dst, l.cp_other_collider, cp.other_collider);
    put(dst, l.cp_rigidbody, cp.rigidbody);
    put(dst, l.cp_other_rigidbody, cp.other_rigidbody);
    put(dst, l.cp_enabled, cp.enabled);
}

int32_t fill_contact_span(ManagedSpanWrapper* span, const SmallBuf<ContactResult, 32>& pts) {
    if (!span || !span->begin || span->length <= 0) return 0;
    const int32_t n = std::min<int32_t>(span->length, int32_t(pts.size()));
    if (n > 0) std::memcpy(span->begin, pts.data(), size_t(n) * sizeof(ContactResult));
    return n;
}

int32_t fill_contact_list(BlittableListWrapper* w, const SmallBuf<ContactResult, 32>& pts) {
    if (!w) return 0;
    const int32_t n = int32_t(pts.size());
    if (w->array.data && w->array.size >= n) {
        if (n > 0) std::memcpy(w->array.data, pts.data(), size_t(n) * sizeof(ContactResult));
        w->list_size = n;
        w->array.update_flags = bindings::BlittableUpdateFlags::kSizeChanged;
        return n;
    }
    bindings::fill_blittable_array(&w->array, pts.data(), pts.size(), sizeof(ContactResult));
    w->list_size = n;
    return n;
}

// Legacy (Unity 2020/2021/2022) ContactPoint2D[] output: handles both 56-byte (pre-2022) and 64-byte layouts.
int32_t fill_contact_managed_array(Il2CppArray* arr, const SmallBuf<ContactResult, 32>& pts) {
    if (!arr) return 0;
    const size_t len = il2cpp::il2cpp_array_length(arr);
    const size_t n = std::min(len, pts.size());
    if (n == 0) return 0;
    auto* dst = static_cast<uint8_t*>(managed::array_data(arr));
    if (!dst) return 0;
    const Collision2DLayout& l = collision_layout();
    if (l.contact && l.cp_size > 0) {
        for (size_t i = 0; i < n; i++) write_contact_point_dynamic(dst + i * l.cp_size, pts[i], l);
    } else {
        std::memcpy(dst, pts.data(), n * sizeof(ContactResult));
    }
    return int32_t(n);
}

// Legacy (Unity 2020/2021/2022) List<ContactPoint2D> output: handles both 56-byte (pre-2022) and 64-byte layouts.
int32_t fill_contact_managed_list(Il2CppObject* list, const SmallBuf<ContactResult, 32>& pts) {
    if (!list) return 0;
    const bindings::ListLayout* ll = bindings::list_layout(il2cpp::il2cpp_object_get_class(list));
    if (!ll || !ll->elem || ll->elem_size <= 0) return 0;
    const size_t n = pts.size();
    if (n > bindings::detail::kMaxListCount) return 0;
    auto* base = reinterpret_cast<uint8_t*>(list);
    Il2CppArray* arr = *reinterpret_cast<Il2CppArray**>(base + ll->items);
    if (n > 0 && (!arr || il2cpp::il2cpp_array_length(arr) < n)) {
        const size_t have = arr ? il2cpp::il2cpp_array_length(arr) : 0;
        Il2CppArray* fresh = il2cpp::il2cpp_array_new(ll->elem, bindings::detail::next_list_capacity(have, n));
        if (!fresh) return 0;
        arr = fresh;
        managed::store_ref(list, base + ll->items, reinterpret_cast<Il2CppObject*>(arr));
    }
    const int32_t count = int32_t(n);
    std::memcpy(base + ll->size, &count, sizeof count);
    bindings::detail::bump_list_version(base, ll);
    if (n > 0 && arr) {
        auto* dst = static_cast<uint8_t*>(managed::array_data(arr));
        if (dst) {
            const Collision2DLayout& cl = collision_layout();
            if (cl.contact && cl.cp_size == size_t(ll->elem_size)) {
                for (size_t i = 0; i < n; i++) write_contact_point_dynamic(dst + i * cl.cp_size, pts[i], cl);
            } else if (size_t(ll->elem_size) == sizeof(ContactResult)) {
                std::memcpy(dst, pts.data(), n * sizeof(ContactResult));
            }
        }
    }
    return count;
}

// The Collision2D `self` (side 0: the event's collider a, 1: b) receives.
// When `reuse` (Physics2D.reuseCollisionCallbacks) is true, reuses a GC-rooted Collision2D + ContactPoint2D[] per
// reentrancy depth (growing the array only when a collision has more contacts than seen before). When false, allocates
// a fresh Collision2D and ContactPoint2D[] every time so previously delivered instances are never mutated.
Il2CppObject* make_collision(const Event& e, int side, bool reuse) {
    const Collision2DLayout& l = collision_layout();
    if (!l.ok) return nullptr;
    Il2CppObject* obj = nullptr;
    Il2CppArray* arr = nullptr;
    const bool want_contacts = l.contact && l.reused_contacts >= 0 && l.cp_size;
    if (reuse && g_reused_collision_depth >= 0 && g_reused_collision_depth < kMaxReusedCollisionDepth &&
        il2cpp::il2cpp_gchandle_new) {
        ReusedCollisionSlot& slot = g_reused_collisions[g_reused_collision_depth];
        if (!slot.obj || slot.collision_klass != l.collision || slot.contact_klass != l.contact) {
            if (slot.handle && il2cpp::il2cpp_gchandle_free) il2cpp::il2cpp_gchandle_free(slot.handle);
            slot = {};
            slot.obj = il2cpp::il2cpp_object_new(l.collision);
            if (!slot.obj) return nullptr;
            slot.handle = il2cpp::il2cpp_gchandle_new(slot.obj, false);
            slot.collision_klass = l.collision;
            slot.contact_klass = l.contact;
        }
        obj = slot.obj;
        // Unity's Collision2D.contacts lazily caches into m_LegacyContacts, which GetContact/GetContacts then prefer
        // over m_ReusedContacts; clear it on every reuse so stale contacts from an earlier callback are never observed.
        if (l.legacy_contacts >= 0) {
            managed::store_ref(obj, reinterpret_cast<uint8_t*>(obj) + l.legacy_contacts, nullptr);
        }
        if (want_contacts) {
            const size_t needed = e.contacts.size();
            if (!slot.contacts || slot.contacts_cap < needed) {
                const size_t cap = std::max<size_t>(needed, 4);
                slot.contacts = il2cpp::il2cpp_array_new(l.contact, cap);
                slot.contacts_cap = slot.contacts ? cap : 0;
                managed::store_ref(obj, reinterpret_cast<uint8_t*>(obj) + l.reused_contacts,
                                   reinterpret_cast<Il2CppObject*>(slot.contacts));
            }
            arr = slot.contacts;
        }
    } else {
        obj = il2cpp::il2cpp_object_new(l.collision);
        if (!obj) return nullptr;
        if (want_contacts) {
            arr = il2cpp::il2cpp_array_new(l.contact, e.contacts.size());
            managed::store_ref(obj, reinterpret_cast<uint8_t*>(obj) + l.reused_contacts,
                               reinterpret_cast<Il2CppObject*>(arr));
        }
    }
    auto* b = reinterpret_cast<uint8_t*>(obj);
    const int32_t self = side ? e.collider_b : e.collider_a, other = side ? e.collider_a : e.collider_b;
    const int32_t self_body = side ? e.body_b : e.body_a, other_body = side ? e.body_a : e.body_b;
    const Vector2 vs = side ? e.velocity_b : e.velocity_a, vo = side ? e.velocity_a : e.velocity_b;
    const Vector2 rel{vo.x - vs.x, vo.y - vs.y};
    put(b, l.collider, other);
    put(b, l.other_collider, self);
    put(b, l.rigidbody, other_body);
    put(b, l.other_rigidbody, self_body);
    put(b, l.relative_velocity, rel);
    put(b, l.enabled, int32_t(e.enabled ? 1 : 0));
    put(b, l.contact_count, int32_t(e.contacts.size()));
    if (arr && !e.contacts.empty()) {
        auto* data = static_cast<uint8_t*>(managed::array_data(arr));
        for (size_t i = 0; i < e.contacts.size(); i++) {
            const ContactPoint& cp = e.contacts[i];
            uint8_t* p = data + i * l.cp_size;
            // Stored normals point from collider b to collider a; b's view is the other way round.
            const Vector2 n = side ? Vector2{-cp.normal.x, -cp.normal.y} : cp.normal;
            put(p, l.cp_point, cp.point);
            put(p, l.cp_normal, n);
            put(p, l.cp_rel, rel);
            put(p, l.cp_friction, e.friction);
            put(p, l.cp_bounciness, e.bounciness);
            put(p, l.cp_separation, cp.separation);
            put(p, l.cp_normal_impulse, cp.normal_impulse);
            put(p, l.cp_tangent_impulse, cp.tangent_impulse);
            put(p, l.cp_collider, other);
            put(p, l.cp_other_collider, self);
            put(p, l.cp_rigidbody, other_body);
            put(p, l.cp_other_rigidbody, self_body);
            put(p, l.cp_enabled, int32_t(cp.enabled ? 1 : 0));
        }
    }
    return obj;
}

player::Physics2DMessage physics_msg_kind(EventKind k) {
    switch (k) {
        case EventKind::TriggerEnter: return player::Physics2DMessage::TriggerEnter2D;
        case EventKind::TriggerStay: return player::Physics2DMessage::TriggerStay2D;
        case EventKind::TriggerExit: return player::Physics2DMessage::TriggerExit2D;
        case EventKind::CollisionEnter: return player::Physics2DMessage::CollisionEnter2D;
        case EventKind::CollisionStay: return player::Physics2DMessage::CollisionStay2D;
        case EventKind::CollisionExit: return player::Physics2DMessage::CollisionExit2D;
    }
    return player::Physics2DMessage::TriggerEnter2D;
}

bool is_trigger_event(EventKind k) {
    return k == EventKind::TriggerEnter || k == EventKind::TriggerStay || k == EventKind::TriggerExit;
}

// A collider still there for a message: not destroyed. Whether an Enter or Stay is sent at all is physics2d's
// dispatch's call (both colliders in the world); once the first side got it, a handler that disables, deactivates or
// destroys either collider doesn't keep it from the other side (Unity, conformance probe physics2d-exit, "enter").
Collider2D* receiving_collider(int32_t id) {
    Object* o = find_object(id);
    if (!o || !is_collider(o->class_id) || o->destroying) return nullptr;
    auto* c = static_cast<Collider2D*>(o);
    return c->game_object ? c : nullptr;
}

// Each side's scripts get the message: on the collider's GameObject, and on its Rigidbody2D's when that is another.
// Both colliders are checked again before each side (a handler of the first side may destroy either), and the
// argument is only built when a script listens.
uint8_t message_bit(EventKind k) {
    switch (k) {
        case EventKind::TriggerEnter: return player::kPhysicsTriggerEnter2D;
        case EventKind::TriggerStay: return player::kPhysicsTriggerStay2D;
        case EventKind::TriggerExit: return player::kPhysicsTriggerExit2D;
        case EventKind::CollisionEnter: return player::kPhysicsCollisionEnter2D;
        case EventKind::CollisionStay: return player::kPhysicsCollisionStay2D;
        case EventKind::CollisionExit: return player::kPhysicsCollisionExit2D;
    }
    return 0;
}

void send_event(const Event& e) {
    const player::Physics2DMessage msg = physics_msg_kind(e.kind);
    const uint8_t bit = message_bit(e.kind);
    const bool trigger = is_trigger_event(e.kind);
    const bool reuse = !trigger && settings().reuse_collision_callbacks;
    managed::DispatchScope dispatch_scope;
    const uint64_t epoch0 = graveyard_flush_epoch();
    Collider2D* col_a = receiving_collider(e.collider_a);
    Collider2D* col_b = receiving_collider(e.collider_b);
    if (!col_a || !col_b) return;
    auto resolve_col = [epoch0](Collider2D* cached, int32_t id) -> Collider2D* {
        if (graveyard_flush_epoch() != epoch0) return receiving_collider(id);
        return (cached && !cached->destroyed && !cached->destroying && cached->game_object) ? cached : nullptr;
    };
    auto resolve_go = [epoch0](GameObject* cached, int32_t id) -> GameObject* {
        if (graveyard_flush_epoch() != epoch0) {
            Object* g = find_object(id);
            return (g && g->class_id == ClassID::GameObject) ? static_cast<GameObject*>(g) : nullptr;
        }
        return (cached && !cached->destroyed) ? cached : nullptr;
    };

    for (int side = 0; side < 2; side++) {
        Collider2D* self = side ? resolve_col(col_b, e.collider_b) : col_a;
        Collider2D* other = side ? resolve_col(col_a, e.collider_a) : col_b;
        if (!self || !other) return;  // never a message with a gone collider on either side
        GameObject* go = self->game_object;
        GameObject* body_go = nullptr;
        const int32_t body_id = side ? e.body_b : e.body_a;
        if (body_id) {
            Rigidbody2D* rb = (self->attached_id == body_id) ? rigidbody_of(self) : nullptr;
            if (!rb) {
                if (Object* o = find_object(body_id); o && o->class_id == ClassID::Rigidbody2D)
                    rb = static_cast<Rigidbody2D*>(o);
            }
            if (rb) body_go = rb->game_object;
        }
        if (body_go == go) body_go = nullptr;
        const bool to_go = (player::physics_message_mask(go) & bit) != 0;
        const bool to_body = body_go && (player::physics_message_mask(body_go) & bit) != 0;
        if (!to_go && !to_body) continue;
        const int32_t self_id = self->instance_id, other_id = other->instance_id;
        const int32_t go_id = go->instance_id, body_go_id = to_body ? body_go->instance_id : 0;
        Il2CppObject* arg = trigger ? managed::wrapper_of(other) : make_collision(e, side, reuse);
        struct ReusedDepthGuard {
            bool active;
            explicit ReusedDepthGuard(bool on) : active(on) {
                if (active) g_reused_collision_depth++;
            }
            ~ReusedDepthGuard() {
                if (active) g_reused_collision_depth--;
            }
        } depth_guard(reuse && arg != nullptr);
        const bool hash_on = event_hash_enabled();
        if (to_go) {
            if (GameObject* g = resolve_go(go, go_id)) {
                if (hash_on) note_delivered_callback(e.kind, self_id, other_id, go_id);
                player::send_physics_message(g, msg, arg);
            }
        }
        if (body_go_id) {
            if (GameObject* g = resolve_go(body_go, body_go_id)) {
                if (hash_on) note_delivered_callback(e.kind, self_id, other_id, body_go_id);
                player::send_physics_message(g, msg, arg);
            }
        }
    }
}

const bool g_sink_registered = (set_default_event_sink(send_event), true);

}  // namespace

namespace physics2d {
void reset_collision_cache_for_test() {
    g_collision_layout = {};
    for (ReusedCollisionSlot& slot : g_reused_collisions) {
        if (slot.handle && il2cpp::il2cpp_gchandle_free) il2cpp::il2cpp_gchandle_free(slot.handle);
        slot = {};
    }
    g_reused_collision_depth = 0;
}
}  // namespace physics2d

// --- Physics2D: settings ----------------------------------------------------------------------------------------

#define P2D_PROP(type, name, field)                                                                              \
    RADICAL_ICALL("UnityEngine.Physics2D::get_" #name "()", type, physics2d_get_##name, ()) {                   \
        return settings().field;                                                                                 \
    }
#define P2D_SET(type, cstype, name, field, after)                                                                \
    RADICAL_ICALL("UnityEngine.Physics2D::set_" #name "(" cstype ")", void, physics2d_set_##name, (type v)) {    \
        settings().field = v;                                                                                    \
        after;                                                                                                   \
    }

P2D_PROP(int32_t, velocityIterations, velocity_iterations)
P2D_SET(int32_t, "System.Int32", velocityIterations, velocity_iterations, (void)0)
P2D_PROP(int32_t, positionIterations, position_iterations)
P2D_SET(int32_t, "System.Int32", positionIterations, position_iterations, (void)0)
P2D_PROP(bool, queriesHitTriggers, queries_hit_triggers)
P2D_SET(bool, "System.Boolean", queriesHitTriggers, queries_hit_triggers, (void)0)
P2D_PROP(bool, queriesStartInColliders, queries_start_in_colliders)
P2D_SET(bool, "System.Boolean", queriesStartInColliders, queries_start_in_colliders, (void)0)
P2D_PROP(bool, callbacksOnDisable, callbacks_on_disable)
P2D_SET(bool, "System.Boolean", callbacksOnDisable, callbacks_on_disable, (void)0)
P2D_PROP(bool, reuseCollisionCallbacks, reuse_collision_callbacks)
P2D_SET(bool, "System.Boolean", reuseCollisionCallbacks, reuse_collision_callbacks, (void)0)
P2D_PROP(bool, autoSyncTransforms, auto_sync_transforms)
P2D_SET(bool, "System.Boolean", autoSyncTransforms, auto_sync_transforms, (void)0)
P2D_PROP(int32_t, simulationMode, simulation_mode)
P2D_SET(int32_t, "UnityEngine.SimulationMode2D", simulationMode, simulation_mode, (void)0)
P2D_PROP(bool, useSubStepping, use_sub_stepping)
P2D_SET(bool, "System.Boolean", useSubStepping, use_sub_stepping, (void)0)
P2D_PROP(bool, useSubStepContacts, use_sub_step_contacts)
P2D_SET(bool, "System.Boolean", useSubStepContacts, use_sub_step_contacts, (void)0)
P2D_PROP(float, minSubStepFPS, min_sub_step_fps)
P2D_SET(float, "System.Single", minSubStepFPS, min_sub_step_fps, (void)0)
P2D_PROP(int32_t, maxSubStepCount, max_sub_step_count)
P2D_SET(int32_t, "System.Int32", maxSubStepCount, max_sub_step_count, (void)0)
P2D_PROP(float, bounceThreshold, bounce_threshold)
P2D_SET(float, "System.Single", bounceThreshold, bounce_threshold, (void)0)
P2D_PROP(float, contactThreshold, contact_threshold)
P2D_SET(float, "System.Single", contactThreshold, contact_threshold, (void)0)
P2D_PROP(float, maxLinearCorrection, max_linear_correction)
P2D_SET(float, "System.Single", maxLinearCorrection, max_linear_correction, (void)0)
P2D_PROP(float, maxAngularCorrection, max_angular_correction)
P2D_SET(float, "System.Single", maxAngularCorrection, max_angular_correction, (void)0)
P2D_PROP(float, maxTranslationSpeed, max_translation_speed)
P2D_SET(float, "System.Single", maxTranslationSpeed, max_translation_speed, (void)0)
P2D_PROP(float, maxRotationSpeed, max_rotation_speed)
P2D_SET(float, "System.Single", maxRotationSpeed, max_rotation_speed, (void)0)
P2D_PROP(float, defaultContactOffset, default_contact_offset)
P2D_SET(float, "System.Single", defaultContactOffset, default_contact_offset, (void)0)
P2D_PROP(float, baumgarteScale, baumgarte_scale)
P2D_SET(float, "System.Single", baumgarteScale, baumgarte_scale, (void)0)
P2D_PROP(float, baumgarteTOIScale, baumgarte_toi_scale)
P2D_SET(float, "System.Single", baumgarteTOIScale, baumgarte_toi_scale, (void)0)
P2D_PROP(float, timeToSleep, time_to_sleep)
P2D_SET(float, "System.Single", timeToSleep, time_to_sleep, (void)0)
P2D_PROP(float, linearSleepTolerance, linear_sleep_tolerance)
P2D_SET(float, "System.Single", linearSleepTolerance, linear_sleep_tolerance, (void)0)
P2D_PROP(float, angularSleepTolerance, angular_sleep_tolerance)
P2D_SET(float, "System.Single", angularSleepTolerance, angular_sleep_tolerance, (void)0)
#undef P2D_PROP
#undef P2D_SET

RADICAL_ICALL("UnityEngine.Physics2D::get_gravity_Injected(UnityEngine.Vector2&)", void, physics2d_get_gravity,
              (Vector2 * ret)) {
    if (ret) *ret = settings().gravity;
}
RADICAL_ICALL("UnityEngine.Physics2D::set_gravity_Injected(UnityEngine.Vector2&)", void, physics2d_set_gravity,
              (Vector2 * v)) {
    if (!v) return;
    settings().gravity = *v;
    settings_changed();
}
RADICAL_ICALL("UnityEngine.Physics2D::get_simulationLayers_Injected(UnityEngine.LayerMask&)", void,
              physics2d_get_simulation_layers, (int32_t * ret)) {
    if (ret) *ret = int32_t(settings().simulation_layers);
}
RADICAL_ICALL("UnityEngine.Physics2D::set_simulationLayers_Injected(UnityEngine.LayerMask&)", void,
              physics2d_set_simulation_layers, (int32_t * v)) {
    if (v) settings().simulation_layers = uint32_t(*v);
}
RADICAL_ICALL("UnityEngine.Physics2D::SyncTransforms()", void, physics2d_sync_transforms, ()) { sync_transforms(); }

RADICAL_ICALL("UnityEngine.Physics2D::IgnoreLayerCollision_Internal(System.Int32,System.Int32,System.Boolean)", void,
              physics2d_ignore_layer_collision, (int32_t a, int32_t b, bool ignore)) {
    if (a < 0 || a > 31 || b < 0 || b > 31) return;
    Settings& s = settings();
    if (ignore) {
        s.layer_collision[a] &= ~(1u << b);
        s.layer_collision[b] &= ~(1u << a);
    } else {
        s.layer_collision[a] |= 1u << b;
        s.layer_collision[b] |= 1u << a;
    }
    layer_matrix_changed();
}
RADICAL_ICALL("UnityEngine.Physics2D::GetIgnoreLayerCollision_Internal(System.Int32,System.Int32)", bool,
              physics2d_get_ignore_layer_collision, (int32_t a, int32_t b)) {
    if (a < 0 || a > 31 || b < 0 || b > 31) return false;
    return ((settings().layer_collision[a] >> b) & 1u) == 0;
}
RADICAL_ICALL("UnityEngine.Physics2D::SetLayerCollisionMask_Internal(System.Int32,System.Int32)", void,
              physics2d_set_layer_collision_mask, (int32_t layer, int32_t mask)) {
    if (layer < 0 || layer > 31) return;
    Settings& s = settings();
    s.layer_collision[layer] = uint32_t(mask);
    for (int32_t i = 0; i < 32; i++) {  // the matrix stays symmetric
        if ((uint32_t(mask) >> i) & 1u) s.layer_collision[i] |= 1u << layer;
        else s.layer_collision[i] &= ~(1u << layer);
    }
    layer_matrix_changed();
}
RADICAL_ICALL("UnityEngine.Physics2D::GetLayerCollisionMask_Internal(System.Int32)", int32_t,
              physics2d_get_layer_collision_mask, (int32_t layer)) {
    return layer < 0 || layer > 31 ? 0 : int32_t(settings().layer_collision[layer]);
}
RADICAL_ICALL("UnityEngine.Physics2D::IgnoreCollision_Injected(System.IntPtr,System.IntPtr,System.Boolean)", void,
              physics2d_ignore_collision, (intptr_t a, intptr_t b, bool ignore)) {
    set_ignore_collision(col(a), col(b), ignore);
}
RADICAL_ICALL("UnityEngine.Physics2D::GetIgnoreCollision_Injected(System.IntPtr,System.IntPtr)", bool,
              physics2d_get_ignore_collision, (intptr_t a, intptr_t b)) {
    return ignore_collision(col(a), col(b));
}
RADICAL_ICALL("UnityEngine.Physics2D::Simulate_Internal_Injected(UnityEngine.PhysicsScene2D&,System.Single,System.Int32)",
              bool, physics2d_simulate, (int32_t * scene, float dt, int32_t layers)) {
    return simulate(dt, uint32_t(layers));
}

// --- PhysicsScene2D ---------------------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.PhysicsScene2D::IsValid_Internal_Injected(UnityEngine.PhysicsScene2D&)", bool,
              physics_scene2d_is_valid, (int32_t * scene)) {
    return true;  // one world: every scene's handle is it
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::IsEmpty_Internal_Injected(UnityEngine.PhysicsScene2D&)", bool,
              physics_scene2d_is_empty, (int32_t * scene)) {
    return !has_world();
}
RADICAL_ICALL("UnityEngine.PhysicsSceneExtensions2D::GetPhysicsScene_Internal_Injected(UnityEngine.SceneManagement.Scene&,UnityEngine.PhysicsScene2D&)",
              void, physics_scene2d_of_scene, (int32_t * scene, int32_t* ret)) {
    if (ret) *ret = 0;
}

// Raycasts.
RADICAL_ICALL("UnityEngine.PhysicsScene2D::Raycast_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.RaycastHit2D&)",
              void, physics_scene2d_raycast,
              (int32_t * scene, Vector2* origin, Vector2* dir, float distance, ContactFilter* f, RaycastHit2D* ret)) {
    if (!ret) return;
    *ret = {};
    if (!origin || !dir) return;
    Hit h;
    if (raycast_first(*origin, *dir, distance, legacy_filter(f), h)) *ret = to_managed(h);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::RaycastArray_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.ManagedSpanWrapper&)",
              int32_t, physics_scene2d_raycast_array,
              (int32_t * scene, Vector2* origin, Vector2* dir, float distance, ContactFilter* f, ManagedSpanWrapper* out)) {
    if (!origin || !dir) return 0;
    if (!out || !out->begin || out->length <= 0) {
        prepare_query();
        return 0;
    }
    if (out->length == 1) {
        Hit h;
        if (!raycast_first(*origin, *dir, distance, legacy_filter(f), h)) return 0;
        *static_cast<RaycastHit2D*>(out->begin) = to_managed(h);
        return 1;
    }
    SmallBuf<Hit, 32> hits;
    raycast_limited(*origin, *dir, distance, legacy_filter(f), size_t(out->length), hits);
    return fill_hit_span(out, hits);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::RaycastArray_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.RaycastHit2D[])",
              int32_t, physics_scene2d_raycast_array_direct,
              (int32_t * scene, Vector2* origin, Vector2* dir, float distance, ContactFilter* f, Il2CppArray* out)) {
    if (!out) return 0;
    ManagedSpanWrapper span{managed::array_data(out), int32_t(il2cpp::il2cpp_array_length(out))};
    return physics_scene2d_raycast_array(scene, origin, dir, distance, f, &span);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::RaycastList_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.BlittableListWrapper&)",
              int32_t, physics_scene2d_raycast_list,
              (int32_t * scene, Vector2* origin, Vector2* dir, float distance, ContactFilter* f, BlittableListWrapper* out)) {
    SmallBuf<Hit, 32> hits;
    if (origin && dir) raycast(*origin, *dir, distance, legacy_filter(f), hits);
    return fill_hit_list(out, hits);
}
RADICAL_ICALL("UnityEngine.Physics2D::RaycastAll_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, physics2d_raycast_all,
              (int32_t * scene, Vector2* origin, Vector2* dir, float distance, ContactFilter* f, BlittableArrayWrapper* ret)) {
    SmallBuf<Hit, 32> hits;
    if (origin && dir) raycast(*origin, *dir, distance, legacy_filter(f), hits);
    fill_hit_array(ret, hits);
}
RADICAL_ICALL("UnityEngine.Physics2D::RaycastAll_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&)",
              Il2CppArray*, physics2d_raycast_all_direct,
              (int32_t * scene, Vector2* origin, Vector2* dir, float distance, ContactFilter* f)) {
    (void)scene;
    SmallBuf<Hit, 32> hits;
    if (origin && dir) raycast(*origin, *dir, distance, legacy_filter(f), hits);
    return new_hit_array(hits);
}

// Linecasts: a raycast from start to end (single hypot, single BVH walk, stack buffer).
RADICAL_ICALL("UnityEngine.PhysicsScene2D::Linecast_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,UnityEngine.ContactFilter2D&,UnityEngine.RaycastHit2D&)",
              void, physics_scene2d_linecast, (int32_t * scene, Vector2* a, Vector2* b, ContactFilter* f, RaycastHit2D* ret)) {
    if (!ret) return;
    *ret = {};
    if (!a || !b) return;
    Hit h;
    if (linecast_first(*a, *b, legacy_filter(f), h)) *ret = to_managed(h);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::LinecastArray_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.ManagedSpanWrapper&)",
              int32_t, physics_scene2d_linecast_array,
              (int32_t * scene, Vector2* a, Vector2* b, ContactFilter* f, ManagedSpanWrapper* out)) {
    if (!a || !b) return 0;
    if (!out || !out->begin || out->length <= 0) {
        prepare_query();
        return 0;
    }
    if (out->length == 1) {
        Hit h;
        if (!linecast_first(*a, *b, legacy_filter(f), h)) return 0;
        *static_cast<RaycastHit2D*>(out->begin) = to_managed(h);
        return 1;
    }
    SmallBuf<Hit, 32> hits;
    linecast_limited(*a, *b, legacy_filter(f), size_t(out->length), hits);
    return fill_hit_span(out, hits);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::LinecastList_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.BlittableListWrapper&)",
              int32_t, physics_scene2d_linecast_list,
              (int32_t * scene, Vector2* a, Vector2* b, ContactFilter* f, BlittableListWrapper* out)) {
    SmallBuf<Hit, 32> hits;
    if (a && b) linecast(*a, *b, legacy_filter(f), hits);
    return fill_hit_list(out, hits);
}
RADICAL_ICALL("UnityEngine.Physics2D::LinecastAll_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, physics2d_linecast_all,
              (int32_t * scene, Vector2* a, Vector2* b, ContactFilter* f, BlittableArrayWrapper* ret)) {
    SmallBuf<Hit, 32> hits;
    if (a && b) linecast(*a, *b, legacy_filter(f), hits);
    fill_hit_array(ret, hits);
}

// Shape casts.
namespace {
void circle_cast_into(const Vector2* o, float r, const Vector2* d, float dist, const ContactFilter* f,
                      SmallBuf<Hit, 32>& out) {
    out.clear();
    if (o && d) shape_cast(0, *o, {r, r}, 0, 0, *d, dist, legacy_filter(f), out);
}
void box_cast_into(const Vector2* o, const Vector2* size, float angle, const Vector2* d, float dist,
                   const ContactFilter* f, SmallBuf<Hit, 32>& out) {
    out.clear();
    if (o && d && size) shape_cast(1, *o, *size, angle, 0, *d, dist, legacy_filter(f), out);
}
void capsule_cast_into(const Vector2* o, const Vector2* size, int32_t dir_kind, float angle, const Vector2* d,
                       float dist, const ContactFilter* f, SmallBuf<Hit, 32>& out) {
    out.clear();
    if (o && d && size) shape_cast(2, *o, *size, angle, dir_kind, *d, dist, legacy_filter(f), out);
}
void first(const SmallBuf<Hit, 32>& hits, RaycastHit2D* ret) {
    if (!ret) return;
    *ret = hits.empty() ? RaycastHit2D{} : to_managed(hits.front());
}
}  // namespace

RADICAL_ICALL("UnityEngine.PhysicsScene2D::CircleCast_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,System.Single,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.RaycastHit2D&)",
              void, physics_scene2d_circle_cast,
              (int32_t * s, Vector2* o, float r, Vector2* d, float dist, ContactFilter* f, RaycastHit2D* ret)) {
    SmallBuf<Hit, 32> hits;
    circle_cast_into(o, r, d, dist, f, hits);
    first(hits, ret);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::CircleCastArray_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,System.Single,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.ManagedSpanWrapper&)",
              int32_t, physics_scene2d_circle_cast_array,
              (int32_t * s, Vector2* o, float r, Vector2* d, float dist, ContactFilter* f, ManagedSpanWrapper* out)) {
    SmallBuf<Hit, 32> hits;
    circle_cast_into(o, r, d, dist, f, hits);
    return fill_hit_span(out, hits);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::CircleCastList_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,System.Single,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.BlittableListWrapper&)",
              int32_t, physics_scene2d_circle_cast_list,
              (int32_t * s, Vector2* o, float r, Vector2* d, float dist, ContactFilter* f, BlittableListWrapper* out)) {
    SmallBuf<Hit, 32> hits;
    circle_cast_into(o, r, d, dist, f, hits);
    return fill_hit_list(out, hits);
}
RADICAL_ICALL("UnityEngine.Physics2D::CircleCastAll_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,System.Single,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, physics2d_circle_cast_all,
              (int32_t * s, Vector2* o, float r, Vector2* d, float dist, ContactFilter* f, BlittableArrayWrapper* ret)) {
    SmallBuf<Hit, 32> hits;
    circle_cast_into(o, r, d, dist, f, hits);
    fill_hit_array(ret, hits);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::BoxCast_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,System.Single,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.RaycastHit2D&)",
              void, physics_scene2d_box_cast,
              (int32_t * s, Vector2* o, Vector2* size, float angle, Vector2* d, float dist, ContactFilter* f,
               RaycastHit2D* ret)) {
    SmallBuf<Hit, 32> hits;
    box_cast_into(o, size, angle, d, dist, f, hits);
    first(hits, ret);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::BoxCastArray_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,System.Single,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.ManagedSpanWrapper&)",
              int32_t, physics_scene2d_box_cast_array,
              (int32_t * s, Vector2* o, Vector2* size, float angle, Vector2* d, float dist, ContactFilter* f,
               ManagedSpanWrapper* out)) {
    SmallBuf<Hit, 32> hits;
    box_cast_into(o, size, angle, d, dist, f, hits);
    return fill_hit_span(out, hits);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::BoxCastList_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,System.Single,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.BlittableListWrapper&)",
              int32_t, physics_scene2d_box_cast_list,
              (int32_t * s, Vector2* o, Vector2* size, float angle, Vector2* d, float dist, ContactFilter* f,
               BlittableListWrapper* out)) {
    SmallBuf<Hit, 32> hits;
    box_cast_into(o, size, angle, d, dist, f, hits);
    return fill_hit_list(out, hits);
}
RADICAL_ICALL("UnityEngine.Physics2D::BoxCastAll_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,System.Single,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, physics2d_box_cast_all,
              (int32_t * s, Vector2* o, Vector2* size, float angle, Vector2* d, float dist, ContactFilter* f,
               BlittableArrayWrapper* ret)) {
    SmallBuf<Hit, 32> hits;
    box_cast_into(o, size, angle, d, dist, f, hits);
    fill_hit_array(ret, hits);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::CapsuleCast_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,UnityEngine.CapsuleDirection2D,System.Single,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.RaycastHit2D&)",
              void, physics_scene2d_capsule_cast,
              (int32_t * s, Vector2* o, Vector2* size, int32_t dk, float angle, Vector2* d, float dist, ContactFilter* f,
               RaycastHit2D* ret)) {
    SmallBuf<Hit, 32> hits;
    capsule_cast_into(o, size, dk, angle, d, dist, f, hits);
    first(hits, ret);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::CapsuleCastArray_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,UnityEngine.CapsuleDirection2D,System.Single,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.ManagedSpanWrapper&)",
              int32_t, physics_scene2d_capsule_cast_array,
              (int32_t * s, Vector2* o, Vector2* size, int32_t dk, float angle, Vector2* d, float dist, ContactFilter* f,
               ManagedSpanWrapper* out)) {
    SmallBuf<Hit, 32> hits;
    capsule_cast_into(o, size, dk, angle, d, dist, f, hits);
    return fill_hit_span(out, hits);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::CapsuleCastList_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,UnityEngine.CapsuleDirection2D,System.Single,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.BlittableListWrapper&)",
              int32_t, physics_scene2d_capsule_cast_list,
              (int32_t * s, Vector2* o, Vector2* size, int32_t dk, float angle, Vector2* d, float dist, ContactFilter* f,
               BlittableListWrapper* out)) {
    SmallBuf<Hit, 32> hits;
    capsule_cast_into(o, size, dk, angle, d, dist, f, hits);
    return fill_hit_list(out, hits);
}
RADICAL_ICALL("UnityEngine.Physics2D::CapsuleCastAll_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,UnityEngine.CapsuleDirection2D,System.Single,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, physics2d_capsule_cast_all,
              (int32_t * s, Vector2* o, Vector2* size, int32_t dk, float angle, Vector2* d, float dist, ContactFilter* f,
               BlittableArrayWrapper* ret)) {
    SmallBuf<Hit, 32> hits;
    capsule_cast_into(o, size, dk, angle, d, dist, f, hits);
    fill_hit_array(ret, hits);
}

// GetRayIntersection: a 3D ray against colliders at their Transform's z.
RADICAL_ICALL("UnityEngine.PhysicsScene2D::GetRayIntersection_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector3&,UnityEngine.Vector3&,System.Single,System.Int32,UnityEngine.RaycastHit2D&)",
              void, physics_scene2d_ray_intersection,
              (int32_t * s, Vector3* o, Vector3* d, float dist, int32_t mask, RaycastHit2D* ret)) {
    SmallBuf<Hit, 32> hits;
    if (o && d) ray_intersection(*o, *d, dist, mask, hits);
    first(hits, ret);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::GetRayIntersectionArray_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector3&,UnityEngine.Vector3&,System.Single,System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&)",
              int32_t, physics_scene2d_ray_intersection_array,
              (int32_t * s, Vector3* o, Vector3* d, float dist, int32_t mask, ManagedSpanWrapper* out)) {
    SmallBuf<Hit, 32> hits;
    if (o && d) ray_intersection(*o, *d, dist, mask, hits);
    return fill_hit_span(out, hits);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::GetRayIntersectionList_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector3&,UnityEngine.Vector3&,System.Single,System.Int32,UnityEngine.Bindings.BlittableListWrapper&)",
              int32_t, physics_scene2d_ray_intersection_list,
              (int32_t * s, Vector3* o, Vector3* d, float dist, int32_t mask, BlittableListWrapper* out)) {
    SmallBuf<Hit, 32> hits;
    if (o && d) ray_intersection(*o, *d, dist, mask, hits);
    return fill_hit_list(out, hits);
}
RADICAL_ICALL("UnityEngine.Physics2D::GetRayIntersectionAll_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector3&,UnityEngine.Vector3&,System.Single,System.Int32,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, physics2d_ray_intersection_all,
              (int32_t * s, Vector3* o, Vector3* d, float dist, int32_t mask, BlittableArrayWrapper* ret)) {
    SmallBuf<Hit, 32> hits;
    if (o && d) ray_intersection(*o, *d, dist, mask, hits);
    fill_hit_array(ret, hits);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::GetRayIntersectionArray_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector3&,UnityEngine.Vector3&,System.Single,System.Int32,UnityEngine.RaycastHit2D[])",
              int32_t, physics_scene2d_ray_intersection_array_direct,
              (int32_t * s, Vector3* o, Vector3* d, float dist, int32_t mask, Il2CppArray* out)) {
    ManagedSpanWrapper span =
        out ? ManagedSpanWrapper{managed::array_data(out), int32_t(il2cpp::il2cpp_array_length(out))}
            : ManagedSpanWrapper{nullptr, 0};
    return physics_scene2d_ray_intersection_array(s, o, d, dist, mask, &span);
}
RADICAL_ICALL("UnityEngine.Physics2D::GetRayIntersectionAll_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector3&,UnityEngine.Vector3&,System.Single,System.Int32)",
              Il2CppArray*, physics2d_ray_intersection_all_direct,
              (int32_t * s, Vector3* o, Vector3* d, float dist, int32_t mask)) {
    (void)s;
    SmallBuf<Hit, 32> hits;
    if (o && d) ray_intersection(*o, *d, dist, mask, hits);
    Il2CppClass* hit_class = managed::find_class("UnityEngine", "RaycastHit2D");
    if (!hit_class) return nullptr;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(hit_class, hits.size());
    if (!arr) return nullptr;
    auto* dst = static_cast<RaycastHit2D*>(managed::array_data(arr));
    for (size_t i = 0; i < hits.size(); i++) dst[i] = to_managed(hits[i]);
    return arr;
}

// Overlaps.
namespace {
void point_overlap_into(const Vector2* p, const ContactFilter* f, SmallBuf<Collider2D*, 32>& out) {
    out.clear();
    if (p) overlap_point(*p, legacy_filter(f), out);
}
void circle_overlap_into(const Vector2* p, float r, const ContactFilter* f, SmallBuf<Collider2D*, 32>& out) {
    out.clear();
    if (p) overlap_shape(0, *p, {r, r}, 0, 0, legacy_filter(f), out);
}
void box_overlap_into(const Vector2* p, const Vector2* size, float angle, const ContactFilter* f,
                      SmallBuf<Collider2D*, 32>& out) {
    out.clear();
    if (p && size) overlap_shape(1, *p, *size, angle, 0, legacy_filter(f), out);
}
void capsule_overlap_into(const Vector2* p, const Vector2* size, int32_t dk, float angle, const ContactFilter* f,
                          SmallBuf<Collider2D*, 32>& out) {
    out.clear();
    if (p && size) overlap_shape(2, *p, *size, angle, dk, legacy_filter(f), out);
}
void collider_overlap_into(intptr_t c, const ContactFilter& f, SmallBuf<Collider2D*, 32>& out) {
    overlap_collider(col(c), f, out);
}
}  // namespace

RADICAL_ICALL("UnityEngine.PhysicsScene2D::OverlapPoint_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.ContactFilter2D&)",
              intptr_t, physics_scene2d_overlap_point, (int32_t * s, Vector2* p, ContactFilter* f)) {
    Collider2D* c = p ? overlap_point_first(*p, legacy_filter(f)) : nullptr;
    return c ? managed::return_object(c) : 0;
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::OverlapPointArray_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.ContactFilter2D&,UnityEngine.Collider2D[])",
              int32_t, physics_scene2d_overlap_point_array, (int32_t * s, Vector2* p, ContactFilter* f, Il2CppArray* out)) {
    SmallBuf<Collider2D*, 32> cols;
    point_overlap_into(p, f, cols);
    return fill_collider_array(out, cols);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::OverlapPointList_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.ContactFilter2D&,System.Collections.Generic.List_UnityEngine_Collider2D)",
              int32_t, physics_scene2d_overlap_point_list, (int32_t * s, Vector2* p, ContactFilter* f, Il2CppObject* out)) {
    SmallBuf<Collider2D*, 32> cols;
    point_overlap_into(p, f, cols);
    return fill_collider_list(out, cols);
}
RADICAL_ICALL("UnityEngine.Physics2D::OverlapPointAll_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.ContactFilter2D&)",
              Il2CppArray*, physics2d_overlap_point_all, (int32_t * s, Vector2* p, ContactFilter* f)) {
    SmallBuf<Collider2D*, 32> cols;
    point_overlap_into(p, f, cols);
    return new_collider_array(cols);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::OverlapCircle_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&)",
              intptr_t, physics_scene2d_overlap_circle, (int32_t * s, Vector2* p, float r, ContactFilter* f)) {
    Collider2D* c = p ? overlap_shape_first(0, *p, {r, r}, 0, 0, legacy_filter(f)) : nullptr;
    return c ? managed::return_object(c) : 0;
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::OverlapCircleArray_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.Collider2D[])",
              int32_t, physics_scene2d_overlap_circle_array,
              (int32_t * s, Vector2* p, float r, ContactFilter* f, Il2CppArray* out)) {
    SmallBuf<Collider2D*, 32> cols;
    circle_overlap_into(p, r, f, cols);
    return fill_collider_array(out, cols);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::OverlapCircleList_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,System.Collections.Generic.List_UnityEngine_Collider2D)",
              int32_t, physics_scene2d_overlap_circle_list,
              (int32_t * s, Vector2* p, float r, ContactFilter* f, Il2CppObject* out)) {
    SmallBuf<Collider2D*, 32> cols;
    circle_overlap_into(p, r, f, cols);
    return fill_collider_list(out, cols);
}
RADICAL_ICALL("UnityEngine.Physics2D::OverlapCircleAll_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&)",
              Il2CppArray*, physics2d_overlap_circle_all, (int32_t * s, Vector2* p, float r, ContactFilter* f)) {
    SmallBuf<Collider2D*, 32> cols;
    circle_overlap_into(p, r, f, cols);
    return new_collider_array(cols);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::OverlapBox_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&)",
              intptr_t, physics_scene2d_overlap_box, (int32_t * s, Vector2* p, Vector2* size, float angle, ContactFilter* f)) {
    Collider2D* c = (p && size) ? overlap_shape_first(1, *p, *size, angle, 0, legacy_filter(f)) : nullptr;
    return c ? managed::return_object(c) : 0;
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::OverlapBoxArray_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.Collider2D[])",
              int32_t, physics_scene2d_overlap_box_array,
              (int32_t * s, Vector2* p, Vector2* size, float angle, ContactFilter* f, Il2CppArray* out)) {
    SmallBuf<Collider2D*, 32> cols;
    box_overlap_into(p, size, angle, f, cols);
    return fill_collider_array(out, cols);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::OverlapBoxList_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,System.Collections.Generic.List_UnityEngine_Collider2D)",
              int32_t, physics_scene2d_overlap_box_list,
              (int32_t * s, Vector2* p, Vector2* size, float angle, ContactFilter* f, Il2CppObject* out)) {
    SmallBuf<Collider2D*, 32> cols;
    box_overlap_into(p, size, angle, f, cols);
    return fill_collider_list(out, cols);
}
RADICAL_ICALL("UnityEngine.Physics2D::OverlapBoxAll_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&)",
              Il2CppArray*, physics2d_overlap_box_all, (int32_t * s, Vector2* p, Vector2* size, float angle, ContactFilter* f)) {
    SmallBuf<Collider2D*, 32> cols;
    box_overlap_into(p, size, angle, f, cols);
    return new_collider_array(cols);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::OverlapCapsule_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,UnityEngine.CapsuleDirection2D,System.Single,UnityEngine.ContactFilter2D&)",
              intptr_t, physics_scene2d_overlap_capsule,
              (int32_t * s, Vector2* p, Vector2* size, int32_t dk, float angle, ContactFilter* f)) {
    Collider2D* c = (p && size) ? overlap_shape_first(2, *p, *size, angle, dk, legacy_filter(f)) : nullptr;
    return c ? managed::return_object(c) : 0;
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::OverlapCapsuleArray_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,UnityEngine.CapsuleDirection2D,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.Collider2D[])",
              int32_t, physics_scene2d_overlap_capsule_array,
              (int32_t * s, Vector2* p, Vector2* size, int32_t dk, float angle, ContactFilter* f, Il2CppArray* out)) {
    SmallBuf<Collider2D*, 32> cols;
    capsule_overlap_into(p, size, dk, angle, f, cols);
    return fill_collider_array(out, cols);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::OverlapCapsuleList_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,UnityEngine.CapsuleDirection2D,System.Single,UnityEngine.ContactFilter2D&,System.Collections.Generic.List_UnityEngine_Collider2D)",
              int32_t, physics_scene2d_overlap_capsule_list,
              (int32_t * s, Vector2* p, Vector2* size, int32_t dk, float angle, ContactFilter* f, Il2CppObject* out)) {
    SmallBuf<Collider2D*, 32> cols;
    capsule_overlap_into(p, size, dk, angle, f, cols);
    return fill_collider_list(out, cols);
}
RADICAL_ICALL("UnityEngine.Physics2D::OverlapCapsuleAll_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,UnityEngine.CapsuleDirection2D,System.Single,UnityEngine.ContactFilter2D&)",
              Il2CppArray*, physics2d_overlap_capsule_all,
              (int32_t * s, Vector2* p, Vector2* size, int32_t dk, float angle, ContactFilter* f)) {
    SmallBuf<Collider2D*, 32> cols;
    capsule_overlap_into(p, size, dk, angle, f, cols);
    return new_collider_array(cols);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::OverlapColliderFilteredArray_Internal_Injected(System.IntPtr,UnityEngine.ContactFilter2D&,UnityEngine.Collider2D[])",
              int32_t, physics_scene2d_overlap_collider_array, (intptr_t c, ContactFilter* f, Il2CppArray* out)) {
    SmallBuf<Collider2D*, 32> cols;
    collider_overlap_into(c, legacy_filter(f), cols);
    return fill_collider_array(out, cols);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::OverlapColliderArray_Internal_Injected(UnityEngine.Collider2D,UnityEngine.ContactFilter2D&,UnityEngine.Collider2D[])",
              int32_t, physics_scene2d_overlap_collider_array_legacy, (Il2CppObject* c, ContactFilter* f, Il2CppArray* out)) {
    return physics_scene2d_overlap_collider_array(managed::cached_ptr(c), f, out);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::OverlapColliderList_Internal_Injected(System.IntPtr,System.Collections.Generic.List_UnityEngine_Collider2D)",
              int32_t, physics_scene2d_overlap_collider_list, (intptr_t c, Il2CppObject* out)) {
    ContactFilter f;
    f.use_triggers = settings().queries_hit_triggers;
    SmallBuf<Collider2D*, 32> cols;
    collider_overlap_into(c, f, cols);
    return fill_collider_list(out, cols);
}
RADICAL_ICALL("UnityEngine.PhysicsScene2D::OverlapColliderFilteredList_Internal_Injected(System.IntPtr,UnityEngine.ContactFilter2D&,System.Collections.Generic.List_UnityEngine_Collider2D)",
              int32_t, physics_scene2d_overlap_collider_filtered_list, (intptr_t c, ContactFilter* f, Il2CppObject* out)) {
    SmallBuf<Collider2D*, 32> cols;
    collider_overlap_into(c, legacy_filter(f), cols);
    return fill_collider_list(out, cols);
}

// Touching, distance, closest point.
RADICAL_ICALL("UnityEngine.Physics2D::IsTouching_Injected(System.IntPtr,System.IntPtr)", bool, physics2d_is_touching,
              (intptr_t a, intptr_t b)) {
    return touching(col(a), col(b));
}
namespace {
bool touching_filtered(Collider2D* self, Collider2D* other_only, const ContactFilter* f) {
    if (!self) return false;
    std::vector<int32_t> ids;
    touching_colliders(self, ids);
    const ContactFilter filter = legacy_filter(f);
    for (int32_t id : ids) {
        Object* o = find_object(id);
        if (!o || !is_collider(o->class_id)) continue;
        auto* c = static_cast<Collider2D*>(o);
        if (other_only && c != other_only) continue;
        if (filter_collider(c, filter)) return true;
    }
    return false;
}
bool touching_layers(Collider2D* self, int32_t mask) {
    ContactFilter f;
    f.use_layer_mask = true;
    f.layer_mask = mask;
    return touching_filtered(self, nullptr, &f);
}
}  // namespace
RADICAL_ICALL("UnityEngine.Physics2D::IsTouching_TwoCollidersWithFilter_Injected(System.IntPtr,System.IntPtr,UnityEngine.ContactFilter2D&)",
              bool, physics2d_is_touching_two_filter, (intptr_t a, intptr_t b, ContactFilter* f)) {
    return touching_filtered(col(a), col(b), f);
}
RADICAL_ICALL("UnityEngine.Physics2D::IsTouching_SingleColliderWithFilter_Injected(System.IntPtr,UnityEngine.ContactFilter2D&)",
              bool, physics2d_is_touching_single_filter, (intptr_t a, ContactFilter* f)) {
    return touching_filtered(col(a), nullptr, f);
}
RADICAL_ICALL("UnityEngine.Physics2D::IsTouchingLayers_Injected(System.IntPtr,System.Int32)", bool,
              physics2d_is_touching_layers, (intptr_t a, int32_t mask)) {
    return touching_layers(col(a), mask);
}

// GetContacts: Unity 6 (ManagedSpanWrapper / BlittableListWrapper / IntPtr) and Unity 2020/2021/2022 overloads.
RADICAL_ICALL("UnityEngine.Physics2D::GetColliderContactsArray_Injected(System.IntPtr,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.ManagedSpanWrapper&)",
              int32_t, physics2d_get_collider_contacts_array,
              (intptr_t c, ContactFilter* f, ManagedSpanWrapper* out)) {
    SmallBuf<ContactResult, 32> pts;
    collider_contacts(col(c), legacy_filter(f), pts);
    return fill_contact_span(out, pts);
}
RADICAL_ICALL("UnityEngine.Physics2D::GetColliderColliderContactsArray_Injected(System.IntPtr,System.IntPtr,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.ManagedSpanWrapper&)",
              int32_t, physics2d_get_collider_collider_contacts_array,
              (intptr_t a, intptr_t b, ContactFilter* f, ManagedSpanWrapper* out)) {
    SmallBuf<ContactResult, 32> pts;
    collider_pair_contacts(col(a), col(b), legacy_filter(f), pts);
    return fill_contact_span(out, pts);
}
RADICAL_ICALL("UnityEngine.Physics2D::GetRigidbodyContactsArray_Injected(System.IntPtr,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.ManagedSpanWrapper&)",
              int32_t, physics2d_get_rigidbody_contacts_array,
              (intptr_t rb, ContactFilter* f, ManagedSpanWrapper* out)) {
    SmallBuf<ContactResult, 32> pts;
    rigidbody_contacts(body(rb), legacy_filter(f), pts);
    return fill_contact_span(out, pts);
}
RADICAL_ICALL("UnityEngine.Physics2D::GetColliderContactsList_Injected(System.IntPtr,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.BlittableListWrapper&)",
              int32_t, physics2d_get_collider_contacts_list,
              (intptr_t c, ContactFilter* f, BlittableListWrapper* out)) {
    SmallBuf<ContactResult, 32> pts;
    collider_contacts(col(c), legacy_filter(f), pts);
    return fill_contact_list(out, pts);
}
RADICAL_ICALL("UnityEngine.Physics2D::GetColliderColliderContactsList_Injected(System.IntPtr,System.IntPtr,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.BlittableListWrapper&)",
              int32_t, physics2d_get_collider_collider_contacts_list,
              (intptr_t a, intptr_t b, ContactFilter* f, BlittableListWrapper* out)) {
    SmallBuf<ContactResult, 32> pts;
    collider_pair_contacts(col(a), col(b), legacy_filter(f), pts);
    return fill_contact_list(out, pts);
}
RADICAL_ICALL("UnityEngine.Physics2D::GetRigidbodyContactsList_Injected(System.IntPtr,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.BlittableListWrapper&)",
              int32_t, physics2d_get_rigidbody_contacts_list,
              (intptr_t rb, ContactFilter* f, BlittableListWrapper* out)) {
    SmallBuf<ContactResult, 32> pts;
    rigidbody_contacts(body(rb), legacy_filter(f), pts);
    return fill_contact_list(out, pts);
}
RADICAL_ICALL("UnityEngine.Physics2D::GetColliderContactsCollidersOnlyArray_Injected(System.IntPtr,UnityEngine.ContactFilter2D&,UnityEngine.Collider2D[])",
              int32_t, physics2d_get_collider_contacts_colliders_array,
              (intptr_t c, ContactFilter* f, Il2CppArray* out)) {
    SmallBuf<Collider2D*, 32> cols;
    collider_contact_colliders(col(c), legacy_filter(f), cols);
    return fill_collider_array(out, cols);
}
RADICAL_ICALL("UnityEngine.Physics2D::GetRigidbodyContactsCollidersOnlyArray_Injected(System.IntPtr,UnityEngine.ContactFilter2D&,UnityEngine.Collider2D[])",
              int32_t, physics2d_get_rigidbody_contacts_colliders_array,
              (intptr_t rb, ContactFilter* f, Il2CppArray* out)) {
    SmallBuf<Collider2D*, 32> cols;
    rigidbody_contact_colliders(body(rb), legacy_filter(f), cols);
    return fill_collider_array(out, cols);
}
RADICAL_ICALL("UnityEngine.Physics2D::GetColliderContactsCollidersOnlyList_Injected(System.IntPtr,UnityEngine.ContactFilter2D&,System.Collections.Generic.List_UnityEngine_Collider2D)",
              int32_t, physics2d_get_collider_contacts_colliders_list,
              (intptr_t c, ContactFilter* f, Il2CppObject* out)) {
    SmallBuf<Collider2D*, 32> cols;
    collider_contact_colliders(col(c), legacy_filter(f), cols);
    return fill_collider_list(out, cols);
}
RADICAL_ICALL("UnityEngine.Physics2D::GetRigidbodyContactsCollidersOnlyList_Injected(System.IntPtr,UnityEngine.ContactFilter2D&,System.Collections.Generic.List_UnityEngine_Collider2D)",
              int32_t, physics2d_get_rigidbody_contacts_colliders_list,
              (intptr_t rb, ContactFilter* f, Il2CppObject* out)) {
    SmallBuf<Collider2D*, 32> cols;
    rigidbody_contact_colliders(body(rb), legacy_filter(f), cols);
    return fill_collider_list(out, cols);
}

// Legacy (Unity 2020/2021/2022) GetContacts overloads taking managed object receivers and arrays/lists directly.
RADICAL_ICALL("UnityEngine.Physics2D::GetColliderContactsArray_Injected(UnityEngine.Collider2D,UnityEngine.ContactFilter2D&,UnityEngine.ContactPoint2D[])",
              int32_t, physics2d_get_collider_contacts_array_legacy,
              (Il2CppObject* c, ContactFilter* f, Il2CppArray* out)) {
    SmallBuf<ContactResult, 32> pts;
    collider_contacts(col(managed::cached_ptr(c)), legacy_filter(f), pts);
    return fill_contact_managed_array(out, pts);
}
RADICAL_ICALL("UnityEngine.Physics2D::GetColliderColliderContactsArray_Injected(UnityEngine.Collider2D,UnityEngine.Collider2D,UnityEngine.ContactFilter2D&,UnityEngine.ContactPoint2D[])",
              int32_t, physics2d_get_collider_collider_contacts_array_legacy,
              (Il2CppObject* a, Il2CppObject* b, ContactFilter* f, Il2CppArray* out)) {
    SmallBuf<ContactResult, 32> pts;
    collider_pair_contacts(col(managed::cached_ptr(a)), col(managed::cached_ptr(b)), legacy_filter(f), pts);
    return fill_contact_managed_array(out, pts);
}
RADICAL_ICALL("UnityEngine.Physics2D::GetRigidbodyContactsArray_Injected(UnityEngine.Rigidbody2D,UnityEngine.ContactFilter2D&,UnityEngine.ContactPoint2D[])",
              int32_t, physics2d_get_rigidbody_contacts_array_legacy,
              (Il2CppObject* rb, ContactFilter* f, Il2CppArray* out)) {
    SmallBuf<ContactResult, 32> pts;
    rigidbody_contacts(body(managed::cached_ptr(rb)), legacy_filter(f), pts);
    return fill_contact_managed_array(out, pts);
}
RADICAL_ICALL("UnityEngine.Physics2D::GetColliderContactsList_Injected(UnityEngine.Collider2D,UnityEngine.ContactFilter2D&,System.Collections.Generic.List_UnityEngine_ContactPoint2D)",
              int32_t, physics2d_get_collider_contacts_list_legacy,
              (Il2CppObject* c, ContactFilter* f, Il2CppObject* out)) {
    SmallBuf<ContactResult, 32> pts;
    collider_contacts(col(managed::cached_ptr(c)), legacy_filter(f), pts);
    return fill_contact_managed_list(out, pts);
}
RADICAL_ICALL("UnityEngine.Physics2D::GetColliderColliderContactsList_Injected(UnityEngine.Collider2D,UnityEngine.Collider2D,UnityEngine.ContactFilter2D&,System.Collections.Generic.List_UnityEngine_ContactPoint2D)",
              int32_t, physics2d_get_collider_collider_contacts_list_legacy,
              (Il2CppObject* a, Il2CppObject* b, ContactFilter* f, Il2CppObject* out)) {
    SmallBuf<ContactResult, 32> pts;
    collider_pair_contacts(col(managed::cached_ptr(a)), col(managed::cached_ptr(b)), legacy_filter(f), pts);
    return fill_contact_managed_list(out, pts);
}
RADICAL_ICALL("UnityEngine.Physics2D::GetRigidbodyContactsList_Injected(UnityEngine.Rigidbody2D,UnityEngine.ContactFilter2D&,System.Collections.Generic.List_UnityEngine_ContactPoint2D)",
              int32_t, physics2d_get_rigidbody_contacts_list_legacy,
              (Il2CppObject* rb, ContactFilter* f, Il2CppObject* out)) {
    SmallBuf<ContactResult, 32> pts;
    rigidbody_contacts(body(managed::cached_ptr(rb)), legacy_filter(f), pts);
    return fill_contact_managed_list(out, pts);
}
RADICAL_ICALL("UnityEngine.Physics2D::GetColliderContactsCollidersOnlyArray_Injected(UnityEngine.Collider2D,UnityEngine.ContactFilter2D&,UnityEngine.Collider2D[])",
              int32_t, physics2d_get_collider_contacts_colliders_array_legacy,
              (Il2CppObject* c, ContactFilter* f, Il2CppArray* out)) {
    return physics2d_get_collider_contacts_colliders_array(managed::cached_ptr(c), f, out);
}
RADICAL_ICALL("UnityEngine.Physics2D::GetRigidbodyContactsCollidersOnlyArray_Injected(UnityEngine.Rigidbody2D,UnityEngine.ContactFilter2D&,UnityEngine.Collider2D[])",
              int32_t, physics2d_get_rigidbody_contacts_colliders_array_legacy,
              (Il2CppObject* rb, ContactFilter* f, Il2CppArray* out)) {
    return physics2d_get_rigidbody_contacts_colliders_array(managed::cached_ptr(rb), f, out);
}
RADICAL_ICALL("UnityEngine.Physics2D::GetColliderContactsCollidersOnlyList_Injected(UnityEngine.Collider2D,UnityEngine.ContactFilter2D&,System.Collections.Generic.List_UnityEngine_Collider2D)",
              int32_t, physics2d_get_collider_contacts_colliders_list_legacy,
              (Il2CppObject* c, ContactFilter* f, Il2CppObject* out)) {
    return physics2d_get_collider_contacts_colliders_list(managed::cached_ptr(c), f, out);
}
RADICAL_ICALL("UnityEngine.Physics2D::GetRigidbodyContactsCollidersOnlyList_Injected(UnityEngine.Rigidbody2D,UnityEngine.ContactFilter2D&,System.Collections.Generic.List_UnityEngine_Collider2D)",
              int32_t, physics2d_get_rigidbody_contacts_colliders_list_legacy,
              (Il2CppObject* rb, ContactFilter* f, Il2CppObject* out)) {
    return physics2d_get_rigidbody_contacts_colliders_list(managed::cached_ptr(rb), f, out);
}
RADICAL_ICALL("UnityEngine.Physics2D::Distance_Internal_Injected(System.IntPtr,System.IntPtr,UnityEngine.ColliderDistance2D&)",
              void, physics2d_distance, (intptr_t a, intptr_t b, ColliderDistance2D* ret)) {
    if (!ret) return;
    const Distance d = collider_distance(col(a), col(b));
    *ret = {d.point_a, d.point_b, d.normal, d.distance, d.valid ? 1 : 0};
}
RADICAL_ICALL("UnityEngine.Physics2D::ClosestPoint_Collider_Injected(UnityEngine.Vector2&,System.IntPtr,UnityEngine.Vector2&)",
              void, physics2d_closest_point_collider, (Vector2 * p, intptr_t c, Vector2* ret)) {
    if (ret && p) *ret = closest_point(col(c), *p);
}
RADICAL_ICALL("UnityEngine.Physics2D::ClosestPoint_Rigidbody_Injected(UnityEngine.Vector2&,System.IntPtr,UnityEngine.Vector2&)",
              void, physics2d_closest_point_body, (Vector2 * p, intptr_t b, Vector2* ret)) {
    if (!ret || !p) return;
    *ret = *p;
    float best = INFINITY;
    SmallBuf<Collider2D*, 32> cols;
    attached_colliders(body(b), true, cols);
    for (Collider2D* c : cols) {
        const Vector2 q = closest_point(c, *p);
        const float d = detmath::hypot(q.x - p->x, q.y - p->y);
        if (d < best) {
            best = d;
            *ret = q;
        }
    }
}

// --- ContactFilter2D --------------------------------------------------------------------------------------------

// Instance methods of the struct: `this` comes as a pointer to the value.
RADICAL_ICALL("UnityEngine.ContactFilter2D::CheckConsistency()", void,
              contact_filter2d_check, (ContactFilter * f)) {
    if (!f) return;
    f->min_normal_angle = std::clamp(f->min_normal_angle, 0.0f, 359.9999f);
    f->max_normal_angle = std::clamp(f->max_normal_angle, 0.0f, 359.9999f);
    if (f->min_depth > f->max_depth) std::swap(f->min_depth, f->max_depth);
}
RADICAL_ICALL("UnityEngine.ContactFilter2D::CheckConsistency_Injected(UnityEngine.ContactFilter2D&)", void,
              contact_filter2d_check_injected, (ContactFilter * f)) {
    contact_filter2d_check(f);
}
RADICAL_ICALL("UnityEngine.ContactFilter2D::IsFilteringNormalAngle_Injected(UnityEngine.ContactFilter2D&,UnityEngine.Vector2&)",
              bool, contact_filter2d_filters_normal, (ContactFilter * f, Vector2* n)) {
    return f && n && !filter_normal(*n, *f);
}
RADICAL_ICALL("UnityEngine.ContactFilter2D::IsFilteringNormalAngleUsingAngle(System.Single)",
              bool, contact_filter2d_filters_angle, (ContactFilter * f, float angle)) {
    const detmath::SinCos n = detmath::sincos(angle * kDeg);
    return f && !filter_normal({n.c, n.s}, *f);
}

// --- Rigidbody2D ------------------------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Rigidbody2D::get_position_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rigidbody2d_get_position, (intptr_t self, Vector2* ret)) {
    if (!ret) return;
    prepare_query();
    const Pose p = body_pose(body(self));
    *ret = {p.x, p.y};
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::set_position_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rigidbody2d_set_position, (intptr_t self, Vector2* v)) {
    if (v) set_body_position(body(self), *v);
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::get_rotation_Injected(System.IntPtr)", float, rigidbody2d_get_rotation,
              (intptr_t self)) {
    prepare_query();
    return body_pose(body(self)).angle / kDeg;
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::set_rotation_Injected(System.IntPtr,System.Single)", void,
              rigidbody2d_set_rotation, (intptr_t self, float deg)) {
    set_body_angle(body(self), deg * kDeg);
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::SetRotation_Angle_Injected(System.IntPtr,System.Single)", void,
              rigidbody2d_set_rotation_angle, (intptr_t self, float deg)) {
    set_body_angle(body(self), deg * kDeg);
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::SetRotation_Quaternion_Injected(System.IntPtr,UnityEngine.Quaternion&)", void,
              rigidbody2d_set_rotation_quaternion, (intptr_t self, Quaternion* q)) {
    set_body_angle(body(self), quaternion_z_angle(q));
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::MovePosition_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rigidbody2d_move_position, (intptr_t self, Vector2* p)) {
    Rigidbody2D* rb = body(self);
    if (!rb || !p || !std::isfinite(p->x) || !std::isfinite(p->y)) return;
    rb->move_position = true;
    rb->move_target = *p;
    note_move(rb, true, false);
}
RADICAL_DIRECT_VOID1("UnityEngine.Rigidbody2D::MovePosition_Injected(UnityEngine.Vector2&)",
                     rigidbody2d_move_position_direct, rigidbody2d_move_position, Vector2*)
RADICAL_ICALL("UnityEngine.Rigidbody2D::MoveRotation_Angle_Injected(System.IntPtr,System.Single)", void,
              rigidbody2d_move_rotation_angle, (intptr_t self, float deg)) {
    if (Rigidbody2D* rb = body(self); rb && std::isfinite(deg)) {
        rb->move_rotation = true;
        rb->move_angle = deg * kDeg;
        note_move(rb, false, true);
    }
}
RADICAL_DIRECT_VOID1("UnityEngine.Rigidbody2D::MoveRotation_Angle(System.Single)",
                     rigidbody2d_move_rotation_angle_direct, rigidbody2d_move_rotation_angle, float)
RADICAL_ICALL("UnityEngine.Rigidbody2D::MoveRotation_Quaternion_Injected(System.IntPtr,UnityEngine.Quaternion&)", void,
              rigidbody2d_move_rotation_quaternion, (intptr_t self, Quaternion* q)) {
    if (Rigidbody2D* rb = body(self); rb && q) {
        rb->move_rotation = true;
        rb->move_angle = quaternion_z_angle(q);
        note_move(rb, false, true);
    }
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::MovePositionAndRotation_Injected(System.IntPtr,UnityEngine.Vector2&,System.Single)",
              void, rigidbody2d_move_position_rotation, (intptr_t self, Vector2* p, float deg)) {
    Rigidbody2D* rb = body(self);
    if (!rb || !p) return;
    rb->move_position = true;
    rb->move_target = *p;
    rb->move_rotation = true;
    rb->move_angle = deg * kDeg;
    note_move(rb, true, true);
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::MovePositionAndRotation_Quaternion_Injected(System.IntPtr,UnityEngine.Vector2&,UnityEngine.Quaternion&)",
              void, rigidbody2d_move_position_rotation_q, (intptr_t self, Vector2* p, Quaternion* q)) {
    Rigidbody2D* rb = body(self);
    if (!rb || !p) return;
    rb->move_position = true;
    rb->move_target = *p;
    rb->move_rotation = true;
    rb->move_angle = quaternion_z_angle(q);
    note_move(rb, true, true);
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::get_linearVelocity_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rigidbody2d_get_velocity, (intptr_t self, Vector2* ret)) {
    if (ret) *ret = body_velocity(body(self));
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::set_linearVelocity_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rigidbody2d_set_velocity, (intptr_t self, Vector2* v)) {
    if (v) set_body_velocity(body(self), *v);
}
RADICAL_DIRECT_VOID1("UnityEngine.Rigidbody2D::get_velocity_Injected(UnityEngine.Vector2&)",
                     rigidbody2d_get_velocity_direct, rigidbody2d_get_velocity, Vector2*)
RADICAL_DIRECT_VOID1("UnityEngine.Rigidbody2D::set_velocity_Injected(UnityEngine.Vector2&)",
                     rigidbody2d_set_velocity_direct, rigidbody2d_set_velocity, Vector2*)
RADICAL_ICALL("UnityEngine.Rigidbody2D::get_linearVelocityX_Injected(System.IntPtr)", float, rigidbody2d_get_velocity_x,
              (intptr_t self)) {
    return body_velocity(body(self)).x;
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::set_linearVelocityX_Injected(System.IntPtr,System.Single)", void,
              rigidbody2d_set_velocity_x, (intptr_t self, float x)) {
    Rigidbody2D* rb = body(self);
    set_body_velocity(rb, {x, body_velocity(rb).y});
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::get_linearVelocityY_Injected(System.IntPtr)", float, rigidbody2d_get_velocity_y,
              (intptr_t self)) {
    return body_velocity(body(self)).y;
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::set_linearVelocityY_Injected(System.IntPtr,System.Single)", void,
              rigidbody2d_set_velocity_y, (intptr_t self, float y)) {
    Rigidbody2D* rb = body(self);
    set_body_velocity(rb, {body_velocity(rb).x, y});
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::get_angularVelocity_Injected(System.IntPtr)", float,
              rigidbody2d_get_angular_velocity, (intptr_t self)) {
    return body_angular_velocity(body(self));
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::set_angularVelocity_Injected(System.IntPtr,System.Single)", void,
              rigidbody2d_set_angular_velocity, (intptr_t self, float v)) {
    set_body_angular_velocity(body(self), v);
}

#define RB_FIELD(type, cstype, name, member)                                                                       \
    RADICAL_ICALL("UnityEngine.Rigidbody2D::get_" #name "_Injected(System.IntPtr)", type, rigidbody2d_get_##name, \
                  (intptr_t self)) {                                                                               \
        Rigidbody2D* rb = body(self);                                                                              \
        return rb ? type(rb->member) : type{};                                                                     \
    }                                                                                                              \
    RADICAL_ICALL("UnityEngine.Rigidbody2D::set_" #name "_Injected(System.IntPtr," cstype ")", void,             \
                  rigidbody2d_set_##name, (intptr_t self, type v)) {                                               \
        if (Rigidbody2D* rb = body(self)) {                                                                        \
            rb->member = decltype(rb->member)(v);                                                                  \
            body_changed(rb);                                                                                      \
        }                                                                                                          \
    }
RB_FIELD(bool, "System.Boolean", useAutoMass, use_auto_mass)
RB_FIELD(float, "System.Single", linearDamping, linear_damping)
RB_FIELD(float, "System.Single", angularDamping, angular_damping)
RB_FIELD(float, "System.Single", gravityScale, gravity_scale)
RB_FIELD(int32_t, "UnityEngine.RigidbodyType2D", bodyType, body_type)
RB_FIELD(bool, "System.Boolean", useFullKinematicContacts, use_full_kinematic_contacts)
RB_FIELD(int32_t, "UnityEngine.RigidbodyConstraints2D", constraints, constraints)
RB_FIELD(bool, "System.Boolean", simulated, simulated)
RB_FIELD(int32_t, "UnityEngine.RigidbodyInterpolation2D", interpolation, interpolation)
RB_FIELD(int32_t, "UnityEngine.RigidbodySleepMode2D", sleepMode, sleep_mode)
RB_FIELD(int32_t, "UnityEngine.CollisionDetectionMode2D", collisionDetectionMode, collision_detection)
#undef RB_FIELD
RADICAL_DIRECT_GET("UnityEngine.Rigidbody2D::get_gravityScale()", float, rigidbody2d_get_gravityScale_direct,
                   rigidbody2d_get_gravityScale)
RADICAL_DIRECT_SET("UnityEngine.Rigidbody2D::set_gravityScale(System.Single)", rigidbody2d_set_gravityScale_direct,
                   rigidbody2d_set_gravityScale, float)
RADICAL_DIRECT_GET("UnityEngine.Rigidbody2D::get_bodyType()", int32_t, rigidbody2d_get_bodyType_direct,
                   rigidbody2d_get_bodyType)
RADICAL_DIRECT_SET("UnityEngine.Rigidbody2D::set_bodyType(UnityEngine.RigidbodyType2D)",
                   rigidbody2d_set_bodyType_direct, rigidbody2d_set_bodyType, int32_t)

RADICAL_ICALL("UnityEngine.Rigidbody2D::get_mass_Injected(System.IntPtr)", float, rigidbody2d_get_mass, (intptr_t self)) {
    Rigidbody2D* rb = body(self);
    if (!rb) return 0;
    apply_pending_shapes();  // an animated collider's new shape counts in this frame's mass
    if (rb->body && rb->use_auto_mass) return rb->body->GetMass();
    return rb->mass;
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::set_mass_Injected(System.IntPtr,System.Single)", void, rigidbody2d_set_mass,
              (intptr_t self, float m)) {
    if (Rigidbody2D* rb = body(self); rb && m > 0) {
        rb->mass = m;
        rb->use_auto_mass = false;
        body_changed(rb);
    }
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::get_freezeRotation_Injected(System.IntPtr)", bool,
              rigidbody2d_get_freeze_rotation, (intptr_t self)) {
    Rigidbody2D* rb = body(self);
    return rb && (rb->constraints & 4);
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::set_freezeRotation_Injected(System.IntPtr,System.Boolean)", void,
              rigidbody2d_set_freeze_rotation, (intptr_t self, bool v)) {
    if (Rigidbody2D* rb = body(self)) {
        rb->constraints = v ? (rb->constraints | 4) : (rb->constraints & ~4);
        body_changed(rb);
    }
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::get_sharedMaterial_Injected(System.IntPtr)", intptr_t,
              rigidbody2d_get_material, (intptr_t self)) {
    Rigidbody2D* rb = body(self);
    return rb ? managed::return_object(material(rb->material_id)) : 0;
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::set_sharedMaterial_Injected(System.IntPtr,System.IntPtr)", void,
              rigidbody2d_set_material, (intptr_t self, intptr_t m)) {
    if (Rigidbody2D* rb = body(self)) {
        PhysicsMaterial2D* pm = mat(m);
        rb->material_id = pm ? pm->instance_id : 0;
        body_changed(rb, true);
    }
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::get_centerOfMass_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rigidbody2d_get_center_of_mass, (intptr_t self, Vector2* ret)) {
    if (!ret) return;
    Rigidbody2D* rb = body(self);
    *ret = {0, 0};
    apply_pending_shapes();
    if (rb && rb->body) *ret = {rb->body->GetLocalCenter().x, rb->body->GetLocalCenter().y};
    else if (rb && rb->center_of_mass_set) *ret = rb->center_of_mass;
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::set_centerOfMass_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rigidbody2d_set_center_of_mass, (intptr_t self, Vector2* v)) {
    if (Rigidbody2D* rb = body(self); rb && v) {
        rb->center_of_mass_set = true;
        rb->center_of_mass = *v;
        body_changed(rb);
    }
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::get_worldCenterOfMass_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rigidbody2d_get_world_center_of_mass, (intptr_t self, Vector2* ret)) {
    if (!ret) return;
    Rigidbody2D* rb = body(self);
    const Pose p = body_pose(rb);
    *ret = {p.x, p.y};
    apply_pending_shapes();
    if (rb && rb->body) *ret = {rb->body->GetWorldCenter().x, rb->body->GetWorldCenter().y};
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::get_inertia_Injected(System.IntPtr)", float, rigidbody2d_get_inertia,
              (intptr_t self)) {
    Rigidbody2D* rb = body(self);
    if (!rb) return 0;
    apply_pending_shapes();
    if (rb->body) return rb->body->GetInertia() - rb->body->GetMass() * b2Dot(rb->body->GetLocalCenter(), rb->body->GetLocalCenter());
    return rb->inertia_override > 0 ? rb->inertia_override : 0;
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::set_inertia_Injected(System.IntPtr,System.Single)", void,
              rigidbody2d_set_inertia, (intptr_t self, float v)) {
    if (Rigidbody2D* rb = body(self); rb && v >= 0) {
        rb->inertia_override = v;
        body_changed(rb);
    }
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::get_excludeLayers_Injected(System.IntPtr,UnityEngine.LayerMask&)", void,
              rigidbody2d_get_exclude_layers, (intptr_t self, int32_t* ret)) {
    Rigidbody2D* rb = body(self);
    if (ret) *ret = rb ? int32_t(rb->exclude_layers) : 0;
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::set_excludeLayers_Injected(System.IntPtr,UnityEngine.LayerMask&)", void,
              rigidbody2d_set_exclude_layers, (intptr_t self, int32_t* v)) {
    if (Rigidbody2D* rb = body(self); rb && v) {
        rb->exclude_layers = uint32_t(*v);
        layer_matrix_changed();
    }
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::get_includeLayers_Injected(System.IntPtr,UnityEngine.LayerMask&)", void,
              rigidbody2d_get_include_layers, (intptr_t self, int32_t* ret)) {
    Rigidbody2D* rb = body(self);
    if (ret) *ret = rb ? int32_t(rb->include_layers) : 0;
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::set_includeLayers_Injected(System.IntPtr,UnityEngine.LayerMask&)", void,
              rigidbody2d_set_include_layers, (intptr_t self, int32_t* v)) {
    if (Rigidbody2D* rb = body(self); rb && v) {
        rb->include_layers = uint32_t(*v);
        layer_matrix_changed();
    }
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::IsSleeping_Injected(System.IntPtr)", bool, rigidbody2d_is_sleeping,
              (intptr_t self)) {
    Rigidbody2D* rb = body(self);
    return rb && rb->body && !rb->body->IsAwake();
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::IsAwake_Injected(System.IntPtr)", bool, rigidbody2d_is_awake, (intptr_t self)) {
    Rigidbody2D* rb = body(self);
    return rb && rb->body && rb->body->IsAwake();
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::Sleep_Injected(System.IntPtr)", void, rigidbody2d_sleep, (intptr_t self)) {
    if (Rigidbody2D* rb = body(self); rb && rb->body) rb->body->SetAwake(false);
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::WakeUp_Injected(System.IntPtr)", void, rigidbody2d_wake_up, (intptr_t self)) {
    if (Rigidbody2D* rb = body(self); rb && rb->body) rb->body->SetAwake(true);
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::GetAttachedColliderCount_Internal_Injected(System.IntPtr,System.Boolean)", int32_t,
              rigidbody2d_attached_count, (intptr_t self, bool triggers)) {
    SmallBuf<Collider2D*, 32> cols;
    attached_colliders(body(self), triggers, cols, /*sort=*/false);
    return int32_t(cols.size());
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::GetAttachedCollidersArray_Internal_Injected(System.IntPtr,UnityEngine.Collider2D[],System.Boolean)",
              int32_t, rigidbody2d_attached_array, (intptr_t self, Il2CppArray* out, bool triggers)) {
    SmallBuf<Collider2D*, 32> cols;
    attached_colliders(body(self), triggers, cols);
    return fill_collider_array(out, cols);
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::GetAttachedCollidersList_Internal_Injected(System.IntPtr,System.Collections.Generic.List_UnityEngine_Collider2D,System.Boolean)",
              int32_t, rigidbody2d_attached_list, (intptr_t self, Il2CppObject* out, bool triggers)) {
    SmallBuf<Collider2D*, 32> cols;
    attached_colliders(body(self), triggers, cols);
    return fill_collider_list(out, cols);
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::get_totalForce_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rigidbody2d_get_total_force, (intptr_t self, Vector2* ret)) {
    if (ret) *ret = {0, 0};  // forces are applied to Box2D and cleared by each step
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::get_totalTorque_Injected(System.IntPtr)", float, rigidbody2d_get_total_torque,
              (intptr_t self)) {
    return 0;
}

// Forces: Box2D keeps them until the next step.
namespace {
b2Body* awake_dynamic(intptr_t self) {
    Rigidbody2D* rb = body(self);
    if (!rb) return nullptr;
    prepare_query();
    return rb->body && rb->body->GetType() == b2_dynamicBody ? rb->body : nullptr;
}
}  // namespace
RADICAL_ICALL("UnityEngine.Rigidbody2D::AddForce_Internal_Injected(System.IntPtr,UnityEngine.Vector2&,UnityEngine.ForceMode2D)",
              void, rigidbody2d_add_force, (intptr_t self, Vector2* f, int32_t mode)) {
    b2Body* b = awake_dynamic(self);
    if (!b || !f) return;
    if (mode == 1) b->ApplyLinearImpulseToCenter({f->x, f->y}, true);
    else b->ApplyForceToCenter({f->x, f->y}, true);
}
RADICAL_DIRECT_VOID2("UnityEngine.Rigidbody2D::AddForce_Injected(UnityEngine.Vector2&,UnityEngine.ForceMode2D)",
                     rigidbody2d_add_force_direct, rigidbody2d_add_force, Vector2*, int32_t)
RADICAL_ICALL("UnityEngine.Rigidbody2D::AddRelativeForce_Internal_Injected(System.IntPtr,UnityEngine.Vector2&,UnityEngine.ForceMode2D)",
              void, rigidbody2d_add_relative_force, (intptr_t self, Vector2* f, int32_t mode)) {
    b2Body* b = awake_dynamic(self);
    if (!b || !f) return;
    const b2Vec2 w = b->GetWorldVector({f->x, f->y});
    if (mode == 1) b->ApplyLinearImpulseToCenter(w, true);
    else b->ApplyForceToCenter(w, true);
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::AddForceAtPosition_Injected(System.IntPtr,UnityEngine.Vector2&,UnityEngine.Vector2&,UnityEngine.ForceMode2D)",
              void, rigidbody2d_add_force_at, (intptr_t self, Vector2* f, Vector2* p, int32_t mode)) {
    b2Body* b = awake_dynamic(self);
    if (!b || !f || !p) return;
    if (mode == 1) b->ApplyLinearImpulse({f->x, f->y}, {p->x, p->y}, true);
    else b->ApplyForce({f->x, f->y}, {p->x, p->y}, true);
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::AddTorque_Injected(System.IntPtr,System.Single,UnityEngine.ForceMode2D)", void,
              rigidbody2d_add_torque, (intptr_t self, float t, int32_t mode)) {
    b2Body* b = awake_dynamic(self);
    if (!b || !std::isfinite(t)) return;
    // Unity's 2D torque and angular impulse are in Newton-meters / Newton-meter-seconds (Box2D's native radian units).
    if (mode == 1) b->ApplyAngularImpulse(t, true);
    else b->ApplyTorque(t, true);
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::GetPoint_Injected(System.IntPtr,UnityEngine.Vector2&,UnityEngine.Vector2&)", void,
              rigidbody2d_get_point, (intptr_t self, Vector2* p, Vector2* ret)) {
    if (!p || !ret) return;
    const Pose pose = body_pose(body(self));
    const Vector2 d{p->x - pose.x, p->y - pose.y};
    *ret = rotate(d, -pose.angle);
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::GetRelativePoint_Injected(System.IntPtr,UnityEngine.Vector2&,UnityEngine.Vector2&)",
              void, rigidbody2d_get_relative_point, (intptr_t self, Vector2* p, Vector2* ret)) {
    if (!p || !ret) return;
    const Pose pose = body_pose(body(self));
    const Vector2 r = rotate(*p, pose.angle);
    *ret = {r.x + pose.x, r.y + pose.y};
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::GetVector_Injected(System.IntPtr,UnityEngine.Vector2&,UnityEngine.Vector2&)", void,
              rigidbody2d_get_vector, (intptr_t self, Vector2* v, Vector2* ret)) {
    if (v && ret) *ret = rotate(*v, -body_pose(body(self)).angle);
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::GetRelativeVector_Injected(System.IntPtr,UnityEngine.Vector2&,UnityEngine.Vector2&)",
              void, rigidbody2d_get_relative_vector, (intptr_t self, Vector2* v, Vector2* ret)) {
    if (v && ret) *ret = rotate(*v, body_pose(body(self)).angle);
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::GetPointVelocity_Injected(System.IntPtr,UnityEngine.Vector2&,UnityEngine.Vector2&)",
              void, rigidbody2d_get_point_velocity, (intptr_t self, Vector2* p, Vector2* ret)) {
    if (!p || !ret) return;
    Rigidbody2D* rb = body(self);
    if (rb && rb->body) {
        const b2Vec2 v = rb->body->GetLinearVelocityFromWorldPoint({p->x, p->y});
        *ret = {v.x, v.y};
    } else {
        *ret = body_velocity(rb);
    }
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::GetRelativePointVelocity_Injected(System.IntPtr,UnityEngine.Vector2&,UnityEngine.Vector2&)",
              void, rigidbody2d_get_relative_point_velocity, (intptr_t self, Vector2* p, Vector2* ret)) {
    if (!p || !ret) return;
    Rigidbody2D* rb = body(self);
    if (rb && rb->body) {
        const b2Vec2 v = rb->body->GetLinearVelocityFromLocalPoint({p->x, p->y});
        *ret = {v.x, v.y};
    } else {
        *ret = body_velocity(rb);
    }
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::IsTouching_Injected(System.IntPtr,System.IntPtr)", bool, rigidbody2d_is_touching,
              (intptr_t self, intptr_t other)) {
    Collider2D* o = col(other);
    SmallBuf<Collider2D*, 32> cols;
    attached_colliders(body(self), true, cols, /*sort=*/false);
    for (Collider2D* c : cols)
        if (touching(c, o)) return true;
    return false;
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::IsTouching_OtherColliderWithFilter_Internal_Injected(System.IntPtr,System.IntPtr,UnityEngine.ContactFilter2D&)",
              bool, rigidbody2d_is_touching_other, (intptr_t self, intptr_t other, ContactFilter* f)) {
    SmallBuf<Collider2D*, 32> cols;
    attached_colliders(body(self), true, cols, /*sort=*/false);
    for (Collider2D* c : cols)
        if (touching_filtered(c, col(other), f)) return true;
    return false;
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::IsTouching_AnyColliderWithFilter_Internal_Injected(System.IntPtr,UnityEngine.ContactFilter2D&)",
              bool, rigidbody2d_is_touching_any, (intptr_t self, ContactFilter* f)) {
    SmallBuf<Collider2D*, 32> cols;
    attached_colliders(body(self), true, cols, /*sort=*/false);
    for (Collider2D* c : cols)
        if (touching_filtered(c, nullptr, f)) return true;
    return false;
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::OverlapPoint_Injected(System.IntPtr,UnityEngine.Vector2&)", bool,
              rigidbody2d_overlap_point, (intptr_t self, Vector2* p)) {
    if (!p) return false;
    SmallBuf<Collider2D*, 32> cols;
    attached_colliders(body(self), true, cols, /*sort=*/false);
    for (Collider2D* c : cols)
        if (collider_overlap_point(c, *p)) return true;
    return false;
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::OverlapArray_Internal_Injected(System.IntPtr,UnityEngine.ContactFilter2D&,UnityEngine.Collider2D[])",
              int32_t, rigidbody2d_overlap_array, (intptr_t self, ContactFilter* f, Il2CppArray* out)) {
    SmallBuf<Collider2D*, 32> all;
    SmallBuf<Collider2D*, 32> mine;
    SmallBuf<Collider2D*, 32> one;
    attached_colliders(body(self), true, mine);
    const ContactFilter filter = legacy_filter(f);
    for (Collider2D* c : mine) {
        overlap_collider(c, filter, one);
        for (Collider2D* o : one)
            if (std::find(all.begin(), all.end(), o) == all.end() && std::find(mine.begin(), mine.end(), o) == mine.end())
                all.push_back(o);
    }
    return fill_collider_array(out, all);
}
namespace {
void body_cast_into(intptr_t self, const Vector2* d, float dist, const ContactFilter* f, SmallBuf<Hit, 32>& out) {
    out.clear();
    if (!d) return;
    ContactFilter filter = f ? *f : ContactFilter{};
    if (!f) filter.use_triggers = settings().queries_hit_triggers;
    SmallBuf<Collider2D*, 32> mine;
    attached_colliders(body(self), true, mine);
    collider_cast(mine.data(), mine.size(), *d, dist, filter, true, out);
}
}  // namespace
RADICAL_ICALL("UnityEngine.Rigidbody2D::CastArray_Internal_Injected(System.IntPtr,UnityEngine.Vector2&,System.Single,System.Boolean,UnityEngine.Bindings.ManagedSpanWrapper&)",
              int32_t, rigidbody2d_cast_array, (intptr_t self, Vector2* d, float dist, bool, ManagedSpanWrapper* out)) {
    SmallBuf<Hit, 32> hits;
    body_cast_into(self, d, dist, nullptr, hits);
    return fill_hit_span(out, hits);
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::CastList_Internal_Injected(System.IntPtr,UnityEngine.Vector2&,System.Single,System.Boolean,UnityEngine.Bindings.BlittableListWrapper&)",
              int32_t, rigidbody2d_cast_list, (intptr_t self, Vector2* d, float dist, bool, BlittableListWrapper* out)) {
    SmallBuf<Hit, 32> hits;
    body_cast_into(self, d, dist, nullptr, hits);
    return fill_hit_list(out, hits);
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::CastFilteredArray_Internal_Injected(System.IntPtr,UnityEngine.Vector2&,System.Single,System.Boolean,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.ManagedSpanWrapper&)",
              int32_t, rigidbody2d_cast_filtered_array,
              (intptr_t self, Vector2* d, float dist, bool, ContactFilter* f, ManagedSpanWrapper* out)) {
    SmallBuf<Hit, 32> hits;
    body_cast_into(self, d, dist, f, hits);
    return fill_hit_span(out, hits);
}
RADICAL_ICALL("UnityEngine.Rigidbody2D::CastFilteredList_Internal_Injected(System.IntPtr,UnityEngine.Vector2&,System.Single,System.Boolean,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.BlittableListWrapper&)",
              int32_t, rigidbody2d_cast_filtered_list,
              (intptr_t self, Vector2* d, float dist, bool, ContactFilter* f, BlittableListWrapper* out)) {
    SmallBuf<Hit, 32> hits;
    body_cast_into(self, d, dist, f, hits);
    return fill_hit_list(out, hits);
}

// --- Collider2D -------------------------------------------------------------------------------------------------

#define COLLIDER_PROP(type, cstype, name, member)                                                                    \
    RADICAL_ICALL("UnityEngine.Collider2D::get_" #name "_Injected(System.IntPtr)", type, collider2d_get_##name,     \
                  (intptr_t self)) {                                                                                 \
        Collider2D* c = col(self);                                                                                   \
        return c ? type(c->member) : type{};                                                                         \
    }                                                                                                                \
    RADICAL_ICALL("UnityEngine.Collider2D::set_" #name "_Injected(System.IntPtr," cstype ")", void,                \
                  collider2d_set_##name, (intptr_t self, type v)) {                                                  \
        if (Collider2D* c = col(self)) {                                                                             \
            c->member = decltype(c->member)(v);                                                                      \
            collider_changed(c);                                                                                     \
        }                                                                                                            \
    }
COLLIDER_PROP(float, "System.Single", density, density)
COLLIDER_PROP(bool, "System.Boolean", isTrigger, is_trigger)
COLLIDER_PROP(bool, "System.Boolean", usedByEffector, used_by_effector)
COLLIDER_PROP(int32_t, "UnityEngine.Collider2D/CompositeOperation", compositeOperation, composite_operation)
COLLIDER_PROP(int32_t, "System.Int32", compositeOrder, composite_order)
COLLIDER_PROP(int32_t, "System.Int32", layerOverridePriority, layer_override_priority)
#undef COLLIDER_PROP
RADICAL_DIRECT_GET("UnityEngine.Collider2D::get_isTrigger()", bool, collider2d_get_isTrigger_direct,
                   collider2d_get_isTrigger)
RADICAL_DIRECT_SET("UnityEngine.Collider2D::set_isTrigger(System.Boolean)", collider2d_set_isTrigger_direct,
                   collider2d_set_isTrigger, bool)

#define COLLIDER_MASK(name, member)                                                                                  \
    RADICAL_ICALL("UnityEngine.Collider2D::get_" #name "_Injected(System.IntPtr,UnityEngine.LayerMask&)", void,     \
                  collider2d_get_##name, (intptr_t self, int32_t* ret)) {                                            \
        Collider2D* c = col(self);                                                                                   \
        if (ret) *ret = c ? int32_t(c->member) : 0;                                                                  \
    }                                                                                                                \
    RADICAL_ICALL("UnityEngine.Collider2D::set_" #name "_Injected(System.IntPtr,UnityEngine.LayerMask&)", void,     \
                  collider2d_set_##name, (intptr_t self, int32_t* v)) {                                              \
        if (Collider2D* c = col(self); c && v) {                                                                     \
            c->member = uint32_t(*v);                                                                                \
            layer_matrix_changed();                                                                                  \
        }                                                                                                            \
    }
COLLIDER_MASK(excludeLayers, exclude_layers)
COLLIDER_MASK(includeLayers, include_layers)
COLLIDER_MASK(forceSendLayers, force_send_layers)
COLLIDER_MASK(forceReceiveLayers, force_receive_layers)
COLLIDER_MASK(contactCaptureLayers, contact_capture_layers)
COLLIDER_MASK(callbackLayers, callback_layers)
#undef COLLIDER_MASK

RADICAL_ICALL("UnityEngine.Collider2D::get_offset_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              collider2d_get_offset, (intptr_t self, Vector2* ret)) {
    Collider2D* c = col(self);
    if (ret) *ret = c ? c->offset : Vector2{0, 0};
}
RADICAL_ICALL("UnityEngine.Collider2D::set_offset_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              collider2d_set_offset, (intptr_t self, Vector2* v)) {
    if (Collider2D* c = col(self); c && v) {
        c->offset = *v;
        collider_changed(c);
    }
}
RADICAL_DIRECT_VOID1("UnityEngine.Collider2D::get_offset_Injected(UnityEngine.Vector2&)",
                     collider2d_get_offset_direct, collider2d_get_offset, Vector2*)
RADICAL_DIRECT_VOID1("UnityEngine.Collider2D::set_offset_Injected(UnityEngine.Vector2&)",
                     collider2d_set_offset_direct, collider2d_set_offset, Vector2*)
static Rigidbody2D* collider2d_attached_body(intptr_t self) {
    Collider2D* c = col(self);
    if (!c) return nullptr;
    prepare_query();
    return rigidbody_of(c);
}
RADICAL_ICALL("UnityEngine.Collider2D::get_attachedRigidbody_Injected(System.IntPtr)", intptr_t,
              collider2d_get_attached_rigidbody, (intptr_t self)) {
    return managed::return_object(collider2d_attached_body(self));
}
RADICAL_DIRECT_GET_OBJ("UnityEngine.Collider2D::get_attachedRigidbody()", collider2d_get_attached_rigidbody_direct,
                       collider2d_attached_body)
RADICAL_ICALL("UnityEngine.Collider2D::get_composite_Injected(System.IntPtr)", intptr_t, collider2d_get_composite,
              (intptr_t self)) {
    return 0;  // CompositeCollider2D is not modelled
}
RADICAL_ICALL("UnityEngine.Collider2D::get_compositeCapable_Injected(System.IntPtr)", bool,
              collider2d_get_composite_capable, (intptr_t self)) {
    Collider2D* c = col(self);
    return c && c->class_id != ClassID::CircleCollider2D && c->class_id != ClassID::CapsuleCollider2D &&
           c->class_id != ClassID::CompositeCollider2D;
}
RADICAL_ICALL("UnityEngine.Collider2D::get_shapeCount_Injected(System.IntPtr)", int32_t, collider2d_get_shape_count,
              (intptr_t self)) {
    Collider2D* c = col(self);
    if (!c) return 0;
    prepare_query();
    return int32_t(c->fixtures.size());
}
RADICAL_ICALL("UnityEngine.Collider2D::get_errorState_Injected(System.IntPtr)", int32_t, collider2d_get_error_state,
              (intptr_t self)) {
    Collider2D* c = col(self);
    if (!c) return 0;
    prepare_query();
    return static_cast<int32_t>(c->error_state);
}
RADICAL_ICALL("UnityEngine.Collider2D::GetShapeHash_Injected(System.IntPtr)", uint32_t, collider2d_get_shape_hash,
              (intptr_t self)) {
    Collider2D* c = col(self);
    return c ? c->shape_version : 0u;
}
RADICAL_ICALL("UnityEngine.Collider2D::get_bounds_Injected(System.IntPtr,UnityEngine.Bounds&)", void,
              collider2d_get_bounds, (intptr_t self, Bounds* ret)) {
    if (!ret) return;
    *ret = {};
    Collider2D* c = col(self);
    Vector2 lo, hi;
    if (!c || !collider_bounds(c, lo, hi)) return;
    const float z = c->game_object && c->game_object->transform() ? c->game_object->transform()->position().z : 0.0f;
    ret->center = {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, z};
    ret->extents = {(hi.x - lo.x) * 0.5f, (hi.y - lo.y) * 0.5f, 0};
}
RADICAL_DIRECT_VOID1("UnityEngine.Collider2D::get_bounds_Injected(UnityEngine.Bounds&)",
                     collider2d_get_bounds_direct, collider2d_get_bounds, Bounds*)
RADICAL_ICALL("UnityEngine.Collider2D::get_sharedMaterial_Injected(System.IntPtr)", intptr_t,
              collider2d_get_material, (intptr_t self)) {
    Collider2D* c = col(self);
    return c ? managed::return_object(material(c->material_id)) : 0;
}
RADICAL_ICALL("UnityEngine.Collider2D::set_sharedMaterial_Injected(System.IntPtr,System.IntPtr)", void,
              collider2d_set_material, (intptr_t self, intptr_t m)) {
    if (Collider2D* c = col(self)) {
        PhysicsMaterial2D* pm = mat(m);
        c->material_id = pm ? pm->instance_id : 0;
        collider_changed(c);
    }
}
RADICAL_DIRECT_GET_OBJ("UnityEngine.Collider2D::get_sharedMaterial()", collider2d_get_material_direct,
                       collider2d_shared_material)
RADICAL_DIRECT_SET_OBJ("UnityEngine.Collider2D::set_sharedMaterial(UnityEngine.PhysicsMaterial2D)",
                       collider2d_set_material_direct, collider2d_set_material)
RADICAL_ICALL("UnityEngine.Collider2D::get_friction_Injected(System.IntPtr)", float, collider2d_get_friction,
              (intptr_t self)) {
    Collider2D* c = col(self);
    if (!c) return 0;
    PhysicsMaterial2D* m = material(c->material_id);
    return m ? m->friction : c->friction;
}
RADICAL_ICALL("UnityEngine.Collider2D::get_bounciness_Injected(System.IntPtr)", float, collider2d_get_bounciness,
              (intptr_t self)) {
    Collider2D* c = col(self);
    if (!c) return 0;
    PhysicsMaterial2D* m = material(c->material_id);
    return m ? m->bounciness : c->bounciness;
}
RADICAL_ICALL("UnityEngine.Collider2D::get_frictionCombine_Injected(System.IntPtr)", int32_t,
              collider2d_get_friction_combine, (intptr_t self)) {
    Collider2D* c = col(self);
    return c ? c->friction_combine : 0;
}
RADICAL_ICALL("UnityEngine.Collider2D::get_bounceCombine_Injected(System.IntPtr)", int32_t,
              collider2d_get_bounce_combine, (intptr_t self)) {
    Collider2D* c = col(self);
    return c ? c->bounce_combine : 0;
}
RADICAL_ICALL("UnityEngine.Collider2D::get_contactMask_Injected(System.IntPtr,UnityEngine.LayerMask&)", void,
              collider2d_get_contact_mask, (intptr_t self, int32_t* ret)) {
    if (!ret) return;
    Collider2D* c = col(self);
    if (!c || !c->game_object) {
        *ret = 0;
        return;
    }
    const int32_t layer = c->game_object->layer & 31;
    *ret = int32_t((settings().layer_collision[layer] | c->include_layers) & ~c->exclude_layers);
}
RADICAL_ICALL("UnityEngine.Collider2D::CanContact_Injected(System.IntPtr,System.IntPtr)", bool, collider2d_can_contact,
              (intptr_t self, intptr_t other)) {
    Collider2D* a = col(self);
    Collider2D* b = col(other);
    if (!a || !b || a == b || !a->game_object || !b->game_object) return false;
    if (ignore_collision(a, b)) return false;
    const int32_t la = a->game_object->layer & 31, lb = b->game_object->layer & 31;
    return ((settings().layer_collision[la] >> lb) & 1u) != 0;
}
RADICAL_ICALL("UnityEngine.Collider2D::IsTouching_Injected(System.IntPtr,System.IntPtr)", bool, collider2d_is_touching,
              (intptr_t self, intptr_t other)) {
    return touching(col(self), col(other));
}
RADICAL_ICALL("UnityEngine.Collider2D::IsTouching_OtherColliderWithFilter_Injected(System.IntPtr,System.IntPtr,UnityEngine.ContactFilter2D&)",
              bool, collider2d_is_touching_other, (intptr_t self, intptr_t other, ContactFilter* f)) {
    return touching_filtered(col(self), col(other), f);
}
RADICAL_ICALL("UnityEngine.Collider2D::IsTouching_AnyColliderWithFilter_Injected(System.IntPtr,UnityEngine.ContactFilter2D&)",
              bool, collider2d_is_touching_any, (intptr_t self, ContactFilter* f)) {
    return touching_filtered(col(self), nullptr, f);
}
RADICAL_ICALL("UnityEngine.Collider2D::IsTouchingLayers_Injected(System.IntPtr,System.Int32)", bool,
              collider2d_is_touching_layers, (intptr_t self, int32_t mask)) {
    return touching_layers(col(self), mask);
}
RADICAL_ICALL("UnityEngine.Collider2D::OverlapPoint_Injected(System.IntPtr,UnityEngine.Vector2&)", bool,
              collider2d_overlap_point, (intptr_t self, Vector2* p)) {
    return p && collider_overlap_point(col(self), *p);
}
RADICAL_DIRECT_CALL1("UnityEngine.Collider2D::OverlapPoint_Injected(UnityEngine.Vector2&)", bool,
                     collider2d_overlap_point_direct, collider2d_overlap_point, Vector2*)
namespace {
void self_cast_into(intptr_t self, const Vector2* d, float dist, const ContactFilter* f, bool ignore_siblings,
                    SmallBuf<Hit, 32>& out) {
    out.clear();
    Collider2D* c = col(self);
    if (!c || !d) return;
    ContactFilter filter = f ? *f : ContactFilter{};
    if (!f) filter.use_triggers = settings().queries_hit_triggers;
    collider_cast(&c, 1, *d, dist, filter, ignore_siblings, out);
}
void self_raycast_into(intptr_t self, const Vector2* d, float dist, const ContactFilter* f, SmallBuf<Hit, 32>& out) {
    out.clear();
    Collider2D* c = col(self);
    if (!c || !d || !c->game_object || !c->game_object->transform()) return;
    // Collider2D.Raycast: from the collider's offset position, ignoring the collider itself.
    const Affine w = world_affine(c->game_object->transform());
    const Vector2 origin = w.apply(c->offset);
    raycast(origin, *d, dist, legacy_filter(f), out);
    size_t write = 0;
    for (size_t i = 0; i < out.size(); i++) {
        if (out[i].collider == c) continue;
        if (write != i) out[write] = out[i];
        write++;
    }
    out.truncate(write);
}
}  // namespace
RADICAL_ICALL("UnityEngine.Collider2D::CastArray_Internal_Injected(System.IntPtr,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,System.Boolean,System.Boolean,UnityEngine.Bindings.ManagedSpanWrapper&)",
              int32_t, collider2d_cast_array,
              (intptr_t self, Vector2* d, float dist, ContactFilter* f, bool siblings, bool, ManagedSpanWrapper* out)) {
    SmallBuf<Hit, 32> hits;
    self_cast_into(self, d, dist, f, siblings, hits);
    return fill_hit_span(out, hits);
}
RADICAL_ICALL("UnityEngine.Collider2D::CastList_Internal_Injected(System.IntPtr,UnityEngine.Vector2&,System.Single,System.Boolean,System.Boolean,UnityEngine.Bindings.BlittableListWrapper&)",
              int32_t, collider2d_cast_list,
              (intptr_t self, Vector2* d, float dist, bool siblings, bool, BlittableListWrapper* out)) {
    SmallBuf<Hit, 32> hits;
    self_cast_into(self, d, dist, nullptr, siblings, hits);
    return fill_hit_list(out, hits);
}
RADICAL_ICALL("UnityEngine.Collider2D::CastListFiltered_Internal_Injected(System.IntPtr,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,System.Boolean,System.Boolean,UnityEngine.Bindings.BlittableListWrapper&)",
              int32_t, collider2d_cast_list_filtered,
              (intptr_t self, Vector2* d, float dist, ContactFilter* f, bool siblings, bool, BlittableListWrapper* out)) {
    SmallBuf<Hit, 32> hits;
    self_cast_into(self, d, dist, f, siblings, hits);
    return fill_hit_list(out, hits);
}
RADICAL_ICALL("UnityEngine.Collider2D::RaycastArray_Internal_Injected(System.IntPtr,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.ManagedSpanWrapper&)",
              int32_t, collider2d_raycast_array,
              (intptr_t self, Vector2* d, float dist, ContactFilter* f, ManagedSpanWrapper* out)) {
    SmallBuf<Hit, 32> hits;
    self_raycast_into(self, d, dist, f, hits);
    return fill_hit_span(out, hits);
}
RADICAL_ICALL("UnityEngine.Collider2D::RaycastList_Internal_Injected(System.IntPtr,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.BlittableListWrapper&)",
              int32_t, collider2d_raycast_list,
              (intptr_t self, Vector2* d, float dist, ContactFilter* f, BlittableListWrapper* out)) {
    SmallBuf<Hit, 32> hits;
    self_raycast_into(self, d, dist, f, hits);
    return fill_hit_list(out, hits);
}

// --- Collider shapes --------------------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.BoxCollider2D::get_size_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              box_collider2d_get_size, (intptr_t self, Vector2* ret)) {
    Collider2D* c = col(self);
    if (ret) *ret = c ? c->size : Vector2{0, 0};
}
RADICAL_ICALL("UnityEngine.BoxCollider2D::set_size_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              box_collider2d_set_size, (intptr_t self, Vector2* v)) {
    if (Collider2D* c = col(self); c && v) {
        c->size = *v;
        collider_changed(c);
    }
}
RADICAL_DIRECT_VOID1("UnityEngine.BoxCollider2D::get_size_Injected(UnityEngine.Vector2&)",
                     box_collider2d_get_size_direct, box_collider2d_get_size, Vector2*)
RADICAL_DIRECT_VOID1("UnityEngine.BoxCollider2D::set_size_Injected(UnityEngine.Vector2&)",
                     box_collider2d_set_size_direct, box_collider2d_set_size, Vector2*)
RADICAL_ICALL("UnityEngine.BoxCollider2D::get_edgeRadius_Injected(System.IntPtr)", float, box_collider2d_get_edge_radius,
              (intptr_t self)) {
    Collider2D* c = col(self);
    return c ? c->edge_radius : 0.0f;
}
RADICAL_ICALL("UnityEngine.BoxCollider2D::set_edgeRadius_Injected(System.IntPtr,System.Single)", void,
              box_collider2d_set_edge_radius, (intptr_t self, float v)) {
    if (Collider2D* c = col(self)) {
        c->edge_radius = std::max(0.0f, v);
        collider_changed(c);
    }
}
RADICAL_ICALL("UnityEngine.BoxCollider2D::get_autoTiling_Injected(System.IntPtr)", bool, box_collider2d_get_auto_tiling,
              (intptr_t self)) {
    Collider2D* c = col(self);
    return c && c->auto_tiling;
}
RADICAL_ICALL("UnityEngine.BoxCollider2D::set_autoTiling_Injected(System.IntPtr,System.Boolean)", void,
              box_collider2d_set_auto_tiling, (intptr_t self, bool v)) {
    if (Collider2D* c = col(self)) c->auto_tiling = v;
}
RADICAL_ICALL("UnityEngine.CircleCollider2D::get_radius_Injected(System.IntPtr)", float, circle_collider2d_get_radius,
              (intptr_t self)) {
    Collider2D* c = col(self);
    return c ? c->radius : 0.0f;
}
RADICAL_ICALL("UnityEngine.CircleCollider2D::set_radius_Injected(System.IntPtr,System.Single)", void,
              circle_collider2d_set_radius, (intptr_t self, float v)) {
    if (Collider2D* c = col(self)) {
        c->radius = std::max(0.0f, v);
        collider_changed(c);
    }
}
RADICAL_DIRECT_GET("UnityEngine.CircleCollider2D::get_radius()", float, circle_collider2d_get_radius_direct,
                   circle_collider2d_get_radius)
RADICAL_DIRECT_SET("UnityEngine.CircleCollider2D::set_radius(System.Single)", circle_collider2d_set_radius_direct,
                   circle_collider2d_set_radius, float)
RADICAL_ICALL("UnityEngine.CapsuleCollider2D::get_size_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              capsule_collider2d_get_size, (intptr_t self, Vector2* ret)) {
    Collider2D* c = col(self);
    if (ret) *ret = c ? c->size : Vector2{0, 0};
}
RADICAL_ICALL("UnityEngine.CapsuleCollider2D::set_size_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              capsule_collider2d_set_size, (intptr_t self, Vector2* v)) {
    if (Collider2D* c = col(self); c && v) {
        c->size = *v;
        collider_changed(c);
    }
}
RADICAL_ICALL("UnityEngine.CapsuleCollider2D::get_direction_Injected(System.IntPtr)", int32_t,
              capsule_collider2d_get_direction, (intptr_t self)) {
    Collider2D* c = col(self);
    return c ? c->direction : 0;
}
RADICAL_ICALL("UnityEngine.CapsuleCollider2D::set_direction_Injected(System.IntPtr,UnityEngine.CapsuleDirection2D)", void,
              capsule_collider2d_set_direction, (intptr_t self, int32_t v)) {
    if (Collider2D* c = col(self)) {
        c->direction = v;
        collider_changed(c);
    }
}
RADICAL_DIRECT_VOID1("UnityEngine.CapsuleCollider2D::get_size_Injected(UnityEngine.Vector2&)",
                     capsule_collider2d_get_size_direct, capsule_collider2d_get_size, Vector2*)
RADICAL_DIRECT_VOID1("UnityEngine.CapsuleCollider2D::set_size_Injected(UnityEngine.Vector2&)",
                     capsule_collider2d_set_size_direct, capsule_collider2d_set_size, Vector2*)
RADICAL_DIRECT_PROP("UnityEngine.CapsuleCollider2D", direction, int32_t, "UnityEngine.CapsuleDirection2D",
                    capsule_collider2d_get_direction, capsule_collider2d_set_direction)

// PolygonCollider2D paths.
RADICAL_ICALL("UnityEngine.PolygonCollider2D::get_pathCount_Injected(System.IntPtr)", int32_t,
              polygon_collider2d_get_path_count, (intptr_t self)) {
    Collider2D* c = col(self);
    return c ? int32_t(c->paths.size()) : 0;
}
RADICAL_ICALL("UnityEngine.PolygonCollider2D::set_pathCount_Injected(System.IntPtr,System.Int32)", void,
              polygon_collider2d_set_path_count, (intptr_t self, int32_t n)) {
    if (Collider2D* c = col(self); c && n >= 0) {
        c->paths.resize(size_t(n));
        collider_changed(c);
    }
}
RADICAL_DIRECT_GET("UnityEngine.PolygonCollider2D::get_pathCount()", int32_t,
                   polygon_collider2d_get_path_count_direct, polygon_collider2d_get_path_count)
RADICAL_DIRECT_SET("UnityEngine.PolygonCollider2D::set_pathCount(System.Int32)",
                   polygon_collider2d_set_path_count_direct, polygon_collider2d_set_path_count, int32_t)
RADICAL_ICALL("UnityEngine.PolygonCollider2D::GetTotalPointCount_Injected(System.IntPtr)", int32_t,
              polygon_collider2d_total_points, (intptr_t self)) {
    Collider2D* c = col(self);
    size_t n = 0;
    if (c)
        for (const auto& p : c->paths) n += p.size();
    return int32_t(n);
}
RADICAL_ICALL("UnityEngine.PolygonCollider2D::get_points_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, polygon_collider2d_get_points, (intptr_t self, BlittableArrayWrapper* ret)) {
    Collider2D* c = col(self);
    fill_array_wrapper(ret, c && !c->paths.empty() ? c->paths[0] : std::vector<Vector2>());
}
RADICAL_ICALL("UnityEngine.PolygonCollider2D::set_points_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, polygon_collider2d_set_points, (intptr_t self, ManagedSpanWrapper* span)) {
    if (Collider2D* c = col(self)) {
        c->paths = {span_points(span)};
        collider_changed(c);
    }
}
RADICAL_ICALL("UnityEngine.PolygonCollider2D::get_points()", Il2CppArray*, polygon_collider2d_get_points_direct,
              (Il2CppObject * self)) {
    Collider2D* c = col(managed::cached_ptr(self));
    return new_vector2_array(c && !c->paths.empty() ? c->paths[0] : std::vector<Vector2>());
}
RADICAL_ICALL("UnityEngine.PolygonCollider2D::set_points(UnityEngine.Vector2[])", void,
              polygon_collider2d_set_points_direct, (Il2CppObject * self, Il2CppArray* points)) {
    if (Collider2D* c = col(managed::cached_ptr(self))) {
        c->paths = {array_points(points)};
        collider_changed(c);
    }
}
RADICAL_ICALL("UnityEngine.PolygonCollider2D::GetPath_Internal_Injected(System.IntPtr,System.Int32,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, polygon_collider2d_get_path, (intptr_t self, int32_t i, BlittableArrayWrapper* ret)) {
    Collider2D* c = col(self);
    fill_array_wrapper(ret, c && i >= 0 && size_t(i) < c->paths.size() ? c->paths[size_t(i)] : std::vector<Vector2>());
}
RADICAL_ICALL("UnityEngine.PolygonCollider2D::SetPath_Internal_Injected(System.IntPtr,System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, polygon_collider2d_set_path, (intptr_t self, int32_t i, ManagedSpanWrapper* span)) {
    if (Collider2D* c = col(self); c && i >= 0) {
        if (size_t(i) >= c->paths.size()) c->paths.resize(size_t(i) + 1);
        c->paths[size_t(i)] = span_points(span);
        collider_changed(c);
    }
}
RADICAL_ICALL("UnityEngine.PolygonCollider2D::GetPath_Internal(System.Int32)", Il2CppArray*,
              polygon_collider2d_get_path_direct, (Il2CppObject * self, int32_t i)) {
    Collider2D* c = col(managed::cached_ptr(self));
    return new_vector2_array(c && i >= 0 && size_t(i) < c->paths.size() ? c->paths[size_t(i)] : std::vector<Vector2>());
}
RADICAL_ICALL("UnityEngine.PolygonCollider2D::SetPath_Internal(System.Int32,UnityEngine.Vector2[])", void,
              polygon_collider2d_set_path_direct, (Il2CppObject * self, int32_t i, Il2CppArray* points)) {
    if (Collider2D* c = col(managed::cached_ptr(self)); c && i >= 0) {
        if (size_t(i) >= c->paths.size()) c->paths.resize(size_t(i) + 1);
        c->paths[size_t(i)] = array_points(points);
        collider_changed(c);
    }
}
RADICAL_ICALL("UnityEngine.PolygonCollider2D::GetPathList_Internal_Injected(System.IntPtr,System.Int32,UnityEngine.Bindings.BlittableListWrapper&)",
              int32_t, polygon_collider2d_get_path_list, (intptr_t self, int32_t i, BlittableListWrapper* out)) {
    Collider2D* c = col(self);
    return fill_list(out, c && i >= 0 && size_t(i) < c->paths.size() ? c->paths[size_t(i)] : std::vector<Vector2>());
}
RADICAL_ICALL("UnityEngine.PolygonCollider2D::SetPathList_Internal_Injected(System.IntPtr,System.Int32,UnityEngine.Bindings.BlittableListWrapper&)",
              void, polygon_collider2d_set_path_list, (intptr_t self, int32_t i, BlittableListWrapper* in)) {
    if (Collider2D* c = col(self); c && i >= 0) {
        if (size_t(i) >= c->paths.size()) c->paths.resize(size_t(i) + 1);
        c->paths[size_t(i)] = list_points(in);
        collider_changed(c);
    }
}
RADICAL_ICALL("UnityEngine.PolygonCollider2D::CreatePrimitive_Internal_Injected(System.IntPtr,System.Int32,UnityEngine.Vector2&,UnityEngine.Vector2&,System.Boolean)",
              void, polygon_collider2d_create_primitive,
              (intptr_t self, int32_t sides, Vector2* scale, Vector2* offset, bool recreate)) {
    Collider2D* c = col(self);
    if (!c || sides < 3 || !scale || !offset) return;
    std::vector<Vector2> p;
    for (int32_t i = 0; i < sides; i++) {
        const float a = 2 * 3.14159265358979f * float(i) / float(sides);
        const detmath::SinCos sc = detmath::sincos(a);
        p.push_back({offset->x + sc.c * scale->x * 0.5f, offset->y + sc.s * scale->y * 0.5f});
    }
    c->paths = {p};
    collider_changed(c);
}
RADICAL_ICALL("UnityEngine.PolygonCollider2D::get_autoTiling_Injected(System.IntPtr)", bool,
              polygon_collider2d_get_auto_tiling, (intptr_t self)) {
    Collider2D* c = col(self);
    return c && c->auto_tiling;
}
RADICAL_ICALL("UnityEngine.PolygonCollider2D::set_autoTiling_Injected(System.IntPtr,System.Boolean)", void,
              polygon_collider2d_set_auto_tiling, (intptr_t self, bool v)) {
    if (Collider2D* c = col(self)) c->auto_tiling = v;
}
RADICAL_ICALL("UnityEngine.PolygonCollider2D::get_useDelaunayMesh_Injected(System.IntPtr)", bool,
              polygon_collider2d_get_delaunay, (intptr_t self)) {
    Collider2D* c = col(self);
    return c && c->use_delaunay_mesh;
}
RADICAL_ICALL("UnityEngine.PolygonCollider2D::set_useDelaunayMesh_Injected(System.IntPtr,System.Boolean)", void,
              polygon_collider2d_set_delaunay, (intptr_t self, bool v)) {
    if (Collider2D* c = col(self)) c->use_delaunay_mesh = v;
}

// EdgeCollider2D points.
RADICAL_ICALL("UnityEngine.EdgeCollider2D::get_edgeRadius_Injected(System.IntPtr)", float, edge_collider2d_get_radius,
              (intptr_t self)) {
    Collider2D* c = col(self);
    return c ? c->edge_radius : 0.0f;
}
RADICAL_ICALL("UnityEngine.EdgeCollider2D::set_edgeRadius_Injected(System.IntPtr,System.Single)", void,
              edge_collider2d_set_radius, (intptr_t self, float v)) {
    if (Collider2D* c = col(self)) {
        c->edge_radius = std::max(0.0f, v);
        collider_changed(c);
    }
}
RADICAL_ICALL("UnityEngine.EdgeCollider2D::get_edgeCount_Injected(System.IntPtr)", int32_t, edge_collider2d_edge_count,
              (intptr_t self)) {
    Collider2D* c = col(self);
    return c && c->points.size() > 1 ? int32_t(c->points.size() - 1) : 0;
}
RADICAL_ICALL("UnityEngine.EdgeCollider2D::get_pointCount_Injected(System.IntPtr)", int32_t,
              edge_collider2d_point_count, (intptr_t self)) {
    Collider2D* c = col(self);
    return c ? int32_t(c->points.size()) : 0;
}
RADICAL_ICALL("UnityEngine.EdgeCollider2D::get_points_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, edge_collider2d_get_points, (intptr_t self, BlittableArrayWrapper* ret)) {
    Collider2D* c = col(self);
    fill_array_wrapper(ret, c ? c->points : std::vector<Vector2>());
}
RADICAL_ICALL("UnityEngine.EdgeCollider2D::set_points_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, edge_collider2d_set_points, (intptr_t self, ManagedSpanWrapper* span)) {
    if (Collider2D* c = col(self)) {
        c->points = span_points(span);
        collider_changed(c);
    }
}
RADICAL_ICALL("UnityEngine.EdgeCollider2D::GetPoints_Injected(System.IntPtr,UnityEngine.Bindings.BlittableListWrapper&)",
              int32_t, edge_collider2d_get_points_list, (intptr_t self, BlittableListWrapper* out)) {
    Collider2D* c = col(self);
    return fill_list(out, c ? c->points : std::vector<Vector2>());
}
RADICAL_ICALL("UnityEngine.EdgeCollider2D::SetPoints_Injected(System.IntPtr,UnityEngine.Bindings.BlittableListWrapper&)",
              bool, edge_collider2d_set_points_list, (intptr_t self, BlittableListWrapper* in)) {
    Collider2D* c = col(self);
    if (!c) return false;
    std::vector<Vector2> pts = list_points(in);
    if (pts.size() < 2) return false;
    c->points = std::move(pts);
    collider_changed(c);
    return true;
}

// --- PlatformEffector2D -----------------------------------------------------------------------------------------

#define EFFECTOR_PROP(cls, type, cstype, name, member)                                                               \
    RADICAL_ICALL("UnityEngine." #cls "::get_" #name "_Injected(System.IntPtr)", type, cls##_get_##name,            \
                  (intptr_t self)) {                                                                                 \
        PlatformEffector2D* e = effector(self);                                                                      \
        return e ? type(e->member) : type{};                                                                         \
    }                                                                                                                \
    RADICAL_ICALL("UnityEngine." #cls "::set_" #name "_Injected(System.IntPtr," cstype ")", void, cls##_set_##name, \
                  (intptr_t self, type v)) {                                                                         \
        if (PlatformEffector2D* e = effector(self)) e->member = decltype(e->member)(v);                              \
    }
EFFECTOR_PROP(Effector2D, bool, "System.Boolean", useColliderMask, use_collider_mask)
EFFECTOR_PROP(Effector2D, int32_t, "System.Int32", colliderMask, collider_mask)
EFFECTOR_PROP(PlatformEffector2D, bool, "System.Boolean", useOneWay, use_one_way)
EFFECTOR_PROP(PlatformEffector2D, bool, "System.Boolean", useOneWayGrouping, use_one_way_grouping)
EFFECTOR_PROP(PlatformEffector2D, bool, "System.Boolean", useSideFriction, use_side_friction)
EFFECTOR_PROP(PlatformEffector2D, bool, "System.Boolean", useSideBounce, use_side_bounce)
EFFECTOR_PROP(PlatformEffector2D, float, "System.Single", surfaceArc, surface_arc)
EFFECTOR_PROP(PlatformEffector2D, float, "System.Single", sideArc, side_arc)
EFFECTOR_PROP(PlatformEffector2D, float, "System.Single", rotationalOffset, rotational_offset)
#undef EFFECTOR_PROP
RADICAL_ICALL("UnityEngine.Effector2D::get_requiresCollider_Injected(System.IntPtr)", bool, effector2d_requires_collider,
              (intptr_t self)) {
    return true;
}
RADICAL_ICALL("UnityEngine.Effector2D::get_designedForTrigger_Injected(System.IntPtr)", bool,
              effector2d_designed_for_trigger, (intptr_t self)) {
    return !effector(self);
}
RADICAL_ICALL("UnityEngine.Effector2D::get_designedForNonTrigger_Injected(System.IntPtr)", bool,
              effector2d_designed_for_non_trigger, (intptr_t self)) {
    return effector(self) != nullptr;
}

// --- PhysicsMaterial2D ------------------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.PhysicsMaterial2D::Create_Internal_Injected(UnityEngine.PhysicsMaterial2D,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, physics_material2d_create, (Il2CppObject * self, ManagedSpanWrapper* name)) {
    if (!self) return;
    auto* m = new PhysicsMaterial2D();
    m->name = name ? managed::to_utf8(name) : std::string();
    m->managed_class = il2cpp::il2cpp_object_get_class(self);
    managed::bind_wrapper(m, self);
}
#define MATERIAL_PROP(type, cstype, name, member)                                                                    \
    RADICAL_ICALL("UnityEngine.PhysicsMaterial2D::get_" #name "_Injected(System.IntPtr)", type,                      \
                  physics_material2d_get_##name, (intptr_t self)) {                                                  \
        PhysicsMaterial2D* m = mat(self);                                                                            \
        return m ? type(m->member) : type{};                                                                         \
    }                                                                                                                \
    RADICAL_ICALL("UnityEngine.PhysicsMaterial2D::set_" #name "_Injected(System.IntPtr," cstype ")", void,         \
                  physics_material2d_set_##name, (intptr_t self, type v)) {                                          \
        if (PhysicsMaterial2D* m = mat(self)) {                                                                      \
            m->member = decltype(m->member)(v);                                                                      \
            material_changed(m);                                                                                     \
        }                                                                                                            \
    }
namespace {
// Colliders using the material (directly or through their body) pick the change up at their rebuild.
void material_changed(PhysicsMaterial2D* m) {
    for (ClassID id : {ClassID::BoxCollider2D, ClassID::CircleCollider2D, ClassID::CapsuleCollider2D,
                       ClassID::PolygonCollider2D, ClassID::EdgeCollider2D, ClassID::CompositeCollider2D})
        for (Collider2D* c : objects_of_class<Collider2D>(id)) {
            Rigidbody2D* rb = rigidbody_of(c);
            if (c->material_id == m->instance_id || (rb && rb->material_id == m->instance_id) ||
                settings().default_material_id == m->instance_id)
                c->changed();
        }
}
}  // namespace
MATERIAL_PROP(float, "System.Single", friction, friction)
MATERIAL_PROP(float, "System.Single", bounciness, bounciness)
MATERIAL_PROP(int32_t, "UnityEngine.PhysicsMaterialCombine2D", frictionCombine, friction_combine)
MATERIAL_PROP(int32_t, "UnityEngine.PhysicsMaterialCombine2D", bounceCombine, bounce_combine)
#undef MATERIAL_PROP

}  // namespace radical

namespace radical {

// --- Joint2D, AnchoredJoint2D, SpringJoint2D, HingeJoint2D, TargetJoint2D, RelativeJoint2D ----------------------
// physics2d::Joint2D. A write that changes nothing does nothing (a script setting the same distance or target every
// FixedUpdate neither wakes the bodies nor resets the joint). Its bodies and enableCollision remake the Box2D joint at
// the next sync; the rest changes it in place there.

namespace {
using namespace physics2d;
using JointT = physics2d::Joint2D;
JointT* joint(intptr_t p) { return object_cast<JointT>(p); }

struct JointAngleLimits2D {
    float lower_angle;
    float upper_angle;
};
static_assert(sizeof(JointAngleLimits2D) == 8, "JointAngleLimits2D layout mismatch");

struct JointMotor2D {
    float motor_speed;
    float max_motor_torque;
};
static_assert(sizeof(JointMotor2D) == 8, "JointMotor2D layout mismatch");

// What a write changes: nothing at the next sync (break settings: read after each step), the joint in place, the
// joint remade, and which auto configuration it asks for again.
enum JointEffect { kNone, kInPlace, kRemake };
template <typename T>
bool same(const T& a, const T& b) {
    return a == b;
}
template <>
bool same<float>(const float& a, const float& b) {
    return std::memcmp(&a, &b, sizeof a) == 0;  // bitwise: NaN stays NaN, -0 isn't 0
}
void joint_written(JointT* j, JointEffect effect, bool anchor, bool distance) {
    if (anchor || distance) {
        physics2d::configure_joint(j, anchor, distance);  // at once, as Unity's setters do
        if (anchor) j->reconfigure = true;                 // and again when the joint is next made
    }
    if (effect == kRemake) j->changed();
    else if (effect != kNone || anchor || distance) j->params_changed();
}

Rigidbody2D* joint2d_attached_body_obj(intptr_t self) {
    JointT* j = joint(self);
    if (!j || !j->game_object) return nullptr;
    for (Component* c : j->game_object->components)
        if (c && c->class_id == ClassID::Rigidbody2D && !c->destroyed && !c->destroying)
            return static_cast<Rigidbody2D*>(c);
    return nullptr;
}

Rigidbody2D* joint2d_connected_body_obj(intptr_t self) {
    JointT* j = joint(self);
    Object* o = j && j->connected_body_id ? find_object(j->connected_body_id) : nullptr;
    return o && o->class_id == ClassID::Rigidbody2D && !o->destroyed ? static_cast<Rigidbody2D*>(o) : nullptr;
}
}  // namespace

#define JOINT_PROP(cls, type, cstype, name, member, effect, re_anchor, re_distance)                                  \
    RADICAL_ICALL("UnityEngine." #cls "::get_" #name "_Injected(System.IntPtr)", type, cls##_get_##name,            \
                  (intptr_t self)) {                                                                                 \
        JointT* j = joint(self);                                                                                    \
        return j ? type(j->member) : type{};                                                                         \
    }                                                                                                                \
    RADICAL_ICALL("UnityEngine." #cls "::set_" #name "_Injected(System.IntPtr," cstype ")", void, cls##_set_##name, \
                  (intptr_t self, type v)) {                                                                         \
        JointT* j = joint(self);                                                                                    \
        if (!j) return;                                                                                              \
        const auto value = decltype(j->member)(v);                                                                   \
        if (same(j->member, value)) return;                                                                         \
        j->member = value;                                                                                           \
        joint_written(j, effect, re_anchor, re_distance);                                                            \
    }                                                                                                                \
    RADICAL_DIRECT_PROP("UnityEngine." #cls, name, type, cstype, cls##_get_##name, cls##_set_##name)

JOINT_PROP(Joint2D, bool, "System.Boolean", enableCollision, enable_collision, kRemake, false, false)
JOINT_PROP(Joint2D, float, "System.Single", breakForce, break_force, kNone, false, false)
JOINT_PROP(Joint2D, float, "System.Single", breakTorque, break_torque, kNone, false, false)
JOINT_PROP(Joint2D, int32_t, "UnityEngine.JointBreakAction2D", breakAction, break_action, kNone, false, false)
// Turning autoConfigureConnectedAnchor on configures again (the anchor, then the distance between the anchors); turning
// autoConfigureDistance on alone doesn't (Unity: the distance follows at the next anchor or body change).
JOINT_PROP(AnchoredJoint2D, bool, "System.Boolean", autoConfigureConnectedAnchor, auto_configure_connected_anchor,
           kInPlace, v, v)
JOINT_PROP(SpringJoint2D, bool, "System.Boolean", autoConfigureDistance, auto_configure_distance, kInPlace, false,
           false)
JOINT_PROP(SpringJoint2D, float, "System.Single", distance, distance, kInPlace, false, false)
JOINT_PROP(SpringJoint2D, float, "System.Single", dampingRatio, damping_ratio, kInPlace, false, false)
JOINT_PROP(SpringJoint2D, float, "System.Single", frequency, frequency, kInPlace, false, false)
JOINT_PROP(HingeJoint2D, bool, "System.Boolean", useMotor, use_motor, kInPlace, false, false)
JOINT_PROP(HingeJoint2D, bool, "System.Boolean", useLimits, use_limits, kInPlace, false, false)
JOINT_PROP(HingeJoint2D, bool, "System.Boolean", useConnectedAnchor, use_connected_anchor, kInPlace, false, false)
JOINT_PROP(TargetJoint2D, bool, "System.Boolean", autoConfigureTarget, auto_configure_target, kInPlace, v, false)
JOINT_PROP(TargetJoint2D, float, "System.Single", maxForce, max_force, kInPlace, false, false)
JOINT_PROP(TargetJoint2D, float, "System.Single", dampingRatio, damping_ratio, kInPlace, false, false)
JOINT_PROP(TargetJoint2D, float, "System.Single", frequency, frequency, kInPlace, false, false)
JOINT_PROP(RelativeJoint2D, float, "System.Single", maxForce, max_force, kInPlace, false, false)
JOINT_PROP(RelativeJoint2D, float, "System.Single", maxTorque, max_torque, kInPlace, false, false)
JOINT_PROP(RelativeJoint2D, float, "System.Single", correctionScale, correction_scale, kInPlace, false, false)
JOINT_PROP(RelativeJoint2D, bool, "System.Boolean", autoConfigureOffset, auto_configure_offset, kInPlace, v, false)
JOINT_PROP(RelativeJoint2D, float, "System.Single", angularOffset, angular_offset, kInPlace, false, false)
#undef JOINT_PROP

RADICAL_ICALL("UnityEngine.Joint2D::get_attachedRigidbody_Injected(System.IntPtr)", intptr_t, joint2d_attached_body,
              (intptr_t self)) {
    return managed::return_object(joint2d_attached_body_obj(self));
}
RADICAL_DIRECT_GET_OBJ("UnityEngine.Joint2D::get_attachedRigidbody()", joint2d_attached_body_direct,
                       joint2d_attached_body_obj)

RADICAL_ICALL("UnityEngine.Joint2D::get_connectedBody_Injected(System.IntPtr)", intptr_t, joint2d_get_connected_body,
              (intptr_t self)) {
    return managed::return_object(joint2d_connected_body_obj(self));
}
RADICAL_DIRECT_GET_OBJ("UnityEngine.Joint2D::get_connectedBody()", joint2d_get_connected_body_direct,
                       joint2d_connected_body_obj)

// Another body: the joint is made again, and auto configured for it.
RADICAL_ICALL("UnityEngine.Joint2D::set_connectedBody_Injected(System.IntPtr,System.IntPtr)", void,
              joint2d_set_connected_body, (intptr_t self, intptr_t value)) {
    if (JointT* j = joint(self)) {
        radical::physics2d::Rigidbody2D* rb = body(value);
        const int32_t id = rb ? rb->instance_id : 0;
        if (id == j->connected_body_id) return;
        j->connected_body_id = id;
        const bool reconfig = j->class_id != ClassID::TargetJoint2D;
        joint_written(j, kRemake, reconfig, reconfig);
    }
}
RADICAL_DIRECT_SET_OBJ("UnityEngine.Joint2D::set_connectedBody(UnityEngine.Rigidbody2D)",
                       joint2d_set_connected_body_direct, joint2d_set_connected_body)

RADICAL_ICALL("UnityEngine.AnchoredJoint2D::get_anchor_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              anchored_joint2d_get_anchor, (intptr_t self, Vector2* ret)) {
    JointT* j = joint(self);
    if (ret) *ret = j ? j->anchor : Vector2{0, 0};
}
RADICAL_DIRECT_VOID1("UnityEngine.AnchoredJoint2D::get_anchor_Injected(UnityEngine.Vector2&)",
                     anchored_joint2d_get_anchor_direct, anchored_joint2d_get_anchor, Vector2*)
// The anchor moved: an auto-configured connected anchor and distance follow it.
RADICAL_ICALL("UnityEngine.AnchoredJoint2D::set_anchor_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              anchored_joint2d_set_anchor, (intptr_t self, const Vector2* v)) {
    if (JointT* j = joint(self); j && v) {
        if (same(j->anchor.x, v->x) && same(j->anchor.y, v->y)) return;
        j->anchor = *v;
        joint_written(j, kInPlace, true, true);
    }
}
RADICAL_DIRECT_VOID1("UnityEngine.AnchoredJoint2D::set_anchor_Injected(UnityEngine.Vector2&)",
                     anchored_joint2d_set_anchor_direct, anchored_joint2d_set_anchor, const Vector2*)
RADICAL_ICALL("UnityEngine.AnchoredJoint2D::get_connectedAnchor_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              anchored_joint2d_get_connected_anchor, (intptr_t self, Vector2* ret)) {
    JointT* j = joint(self);
    if (ret) *ret = j ? j->connected_anchor : Vector2{0, 0};
}
RADICAL_DIRECT_VOID1("UnityEngine.AnchoredJoint2D::get_connectedAnchor_Injected(UnityEngine.Vector2&)",
                     anchored_joint2d_get_connected_anchor_direct, anchored_joint2d_get_connected_anchor, Vector2*)
RADICAL_ICALL("UnityEngine.AnchoredJoint2D::set_connectedAnchor_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              anchored_joint2d_set_connected_anchor, (intptr_t self, const Vector2* v)) {
    if (JointT* j = joint(self); j && v) {
        if (same(j->connected_anchor.x, v->x) && same(j->connected_anchor.y, v->y)) return;
        j->connected_anchor = *v;
        joint_written(j, kInPlace, false, true);
    }
}
RADICAL_DIRECT_VOID1("UnityEngine.AnchoredJoint2D::set_connectedAnchor_Injected(UnityEngine.Vector2&)",
                     anchored_joint2d_set_connected_anchor_direct, anchored_joint2d_set_connected_anchor,
                     const Vector2*)

// HingeJoint2D struct properties and queries.
RADICAL_ICALL("UnityEngine.HingeJoint2D::get_motor_Injected(System.IntPtr,UnityEngine.JointMotor2D&)", void,
              hinge_joint2d_get_motor, (intptr_t self, JointMotor2D* ret)) {
    JointT* j = joint(self);
    if (ret) *ret = j ? JointMotor2D{j->motor_speed, j->motor_max_torque} : JointMotor2D{0, 0};
}
RADICAL_DIRECT_VOID1("UnityEngine.HingeJoint2D::get_motor_Injected(UnityEngine.JointMotor2D&)",
                     hinge_joint2d_get_motor_direct, hinge_joint2d_get_motor, JointMotor2D*)
RADICAL_ICALL("UnityEngine.HingeJoint2D::set_motor_Injected(System.IntPtr,UnityEngine.JointMotor2D&)", void,
              hinge_joint2d_set_motor, (intptr_t self, const JointMotor2D* v)) {
    if (JointT* j = joint(self); j && v) {
        if (same(j->motor_speed, v->motor_speed) && same(j->motor_max_torque, v->max_motor_torque)) return;
        j->motor_speed = v->motor_speed;
        j->motor_max_torque = v->max_motor_torque;
        joint_written(j, kInPlace, false, false);
    }
}
RADICAL_DIRECT_VOID1("UnityEngine.HingeJoint2D::set_motor_Injected(UnityEngine.JointMotor2D&)",
                     hinge_joint2d_set_motor_direct, hinge_joint2d_set_motor, const JointMotor2D*)

RADICAL_ICALL("UnityEngine.HingeJoint2D::get_limits_Injected(System.IntPtr,UnityEngine.JointAngleLimits2D&)", void,
              hinge_joint2d_get_limits, (intptr_t self, JointAngleLimits2D* ret)) {
    JointT* j = joint(self);
    if (ret) *ret = j ? JointAngleLimits2D{j->limits_min, j->limits_max} : JointAngleLimits2D{0, 0};
}
RADICAL_DIRECT_VOID1("UnityEngine.HingeJoint2D::get_limits_Injected(UnityEngine.JointAngleLimits2D&)",
                     hinge_joint2d_get_limits_direct, hinge_joint2d_get_limits, JointAngleLimits2D*)
RADICAL_ICALL("UnityEngine.HingeJoint2D::set_limits_Injected(System.IntPtr,UnityEngine.JointAngleLimits2D&)", void,
              hinge_joint2d_set_limits, (intptr_t self, const JointAngleLimits2D* v)) {
    if (JointT* j = joint(self); j && v) {
        if (same(j->limits_min, v->lower_angle) && same(j->limits_max, v->upper_angle)) return;
        j->limits_min = v->lower_angle;
        j->limits_max = v->upper_angle;
        joint_written(j, kInPlace, false, false);
    }
}
RADICAL_DIRECT_VOID1("UnityEngine.HingeJoint2D::set_limits_Injected(UnityEngine.JointAngleLimits2D&)",
                     hinge_joint2d_set_limits_direct, hinge_joint2d_set_limits, const JointAngleLimits2D*)

RADICAL_ICALL("UnityEngine.HingeJoint2D::get_limitState_Injected(System.IntPtr)", int32_t,
              hinge_joint2d_get_limit_state, (intptr_t self)) {
    return physics2d::hinge_limit_state(joint(self));
}
RADICAL_DIRECT_GET("UnityEngine.HingeJoint2D::get_limitState()", int32_t, hinge_joint2d_get_limit_state_direct,
                   hinge_joint2d_get_limit_state)

RADICAL_ICALL("UnityEngine.HingeJoint2D::get_referenceAngle_Injected(System.IntPtr)", float,
              hinge_joint2d_get_reference_angle, (intptr_t self)) {
    return physics2d::hinge_reference_angle(joint(self));
}
RADICAL_DIRECT_GET("UnityEngine.HingeJoint2D::get_referenceAngle()", float, hinge_joint2d_get_reference_angle_direct,
                   hinge_joint2d_get_reference_angle)

RADICAL_ICALL("UnityEngine.HingeJoint2D::get_jointAngle_Injected(System.IntPtr)", float,
              hinge_joint2d_get_joint_angle, (intptr_t self)) {
    return physics2d::hinge_joint_angle(joint(self));
}
RADICAL_DIRECT_GET("UnityEngine.HingeJoint2D::get_jointAngle()", float, hinge_joint2d_get_joint_angle_direct,
                   hinge_joint2d_get_joint_angle)

RADICAL_ICALL("UnityEngine.HingeJoint2D::get_jointSpeed_Injected(System.IntPtr)", float,
              hinge_joint2d_get_joint_speed, (intptr_t self)) {
    return physics2d::hinge_joint_speed(joint(self));
}
RADICAL_DIRECT_GET("UnityEngine.HingeJoint2D::get_jointSpeed()", float, hinge_joint2d_get_joint_speed_direct,
                   hinge_joint2d_get_joint_speed)

RADICAL_ICALL("UnityEngine.HingeJoint2D::GetMotorTorque_Injected(System.IntPtr,System.Single)", float,
              hinge_joint2d_get_motor_torque, (intptr_t self, float time_step)) {
    return physics2d::hinge_motor_torque(joint(self), time_step);
}
RADICAL_DIRECT_CALL1("UnityEngine.HingeJoint2D::GetMotorTorque(System.Single)", float,
                     hinge_joint2d_get_motor_torque_direct, hinge_joint2d_get_motor_torque, float)

// TargetJoint2D Vector2 properties.
RADICAL_ICALL("UnityEngine.TargetJoint2D::get_anchor_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              target_joint2d_get_anchor, (intptr_t self, Vector2* ret)) {
    JointT* j = joint(self);
    if (ret) *ret = j ? j->anchor : Vector2{0, 0};
}
RADICAL_DIRECT_VOID1("UnityEngine.TargetJoint2D::get_anchor_Injected(UnityEngine.Vector2&)",
                     target_joint2d_get_anchor_direct, target_joint2d_get_anchor, Vector2*)
RADICAL_ICALL("UnityEngine.TargetJoint2D::set_anchor_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              target_joint2d_set_anchor, (intptr_t self, const Vector2* v)) {
    if (JointT* j = joint(self); j && v) {
        if (same(j->anchor.x, v->x) && same(j->anchor.y, v->y)) return;
        j->anchor = *v;
        joint_written(j, kInPlace, true, false);
    }
}
RADICAL_DIRECT_VOID1("UnityEngine.TargetJoint2D::set_anchor_Injected(UnityEngine.Vector2&)",
                     target_joint2d_set_anchor_direct, target_joint2d_set_anchor, const Vector2*)

RADICAL_ICALL("UnityEngine.TargetJoint2D::get_target_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              target_joint2d_get_target, (intptr_t self, Vector2* ret)) {
    JointT* j = joint(self);
    if (ret) *ret = j ? j->target : Vector2{0, 0};
}
RADICAL_DIRECT_VOID1("UnityEngine.TargetJoint2D::get_target_Injected(UnityEngine.Vector2&)",
                     target_joint2d_get_target_direct, target_joint2d_get_target, Vector2*)
RADICAL_ICALL("UnityEngine.TargetJoint2D::set_target_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              target_joint2d_set_target, (intptr_t self, const Vector2* v)) {
    if (JointT* j = joint(self); j && v) {
        if (same(j->target.x, v->x) && same(j->target.y, v->y)) return;
        j->target = *v;
        joint_written(j, kInPlace, false, false);
    }
}
RADICAL_DIRECT_VOID1("UnityEngine.TargetJoint2D::set_target_Injected(UnityEngine.Vector2&)",
                     target_joint2d_set_target_direct, target_joint2d_set_target, const Vector2*)

// RelativeJoint2D Vector2 properties.
RADICAL_ICALL("UnityEngine.RelativeJoint2D::get_linearOffset_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              relative_joint2d_get_linear_offset, (intptr_t self, Vector2* ret)) {
    JointT* j = joint(self);
    if (ret) *ret = j ? j->linear_offset : Vector2{0, 0};
}
RADICAL_DIRECT_VOID1("UnityEngine.RelativeJoint2D::get_linearOffset_Injected(UnityEngine.Vector2&)",
                     relative_joint2d_get_linear_offset_direct, relative_joint2d_get_linear_offset, Vector2*)
RADICAL_ICALL("UnityEngine.RelativeJoint2D::set_linearOffset_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              relative_joint2d_set_linear_offset, (intptr_t self, const Vector2* v)) {
    if (JointT* j = joint(self); j && v) {
        if (same(j->linear_offset.x, v->x) && same(j->linear_offset.y, v->y)) return;
        j->linear_offset = *v;
        joint_written(j, kInPlace, false, false);
    }
}
RADICAL_DIRECT_VOID1("UnityEngine.RelativeJoint2D::set_linearOffset_Injected(UnityEngine.Vector2&)",
                     relative_joint2d_set_linear_offset_direct, relative_joint2d_set_linear_offset, const Vector2*)

RADICAL_ICALL("UnityEngine.RelativeJoint2D::get_target_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              relative_joint2d_get_target, (intptr_t self, Vector2* ret)) {
    if (ret) *ret = physics2d::relative_target(joint(self));
}
RADICAL_DIRECT_VOID1("UnityEngine.RelativeJoint2D::get_target_Injected(UnityEngine.Vector2&)",
                     relative_joint2d_get_target_direct, relative_joint2d_get_target, Vector2*)

// OnJointBreak2D(Joint2D) to the joint's GameObject's scripts (as SendMessage, no receiver needed).
static void send_joint_break(JointT* j) {
    if (!j || !j->game_object || !player::active_in_hierarchy(j->game_object)) return;
    player::send_message(j->game_object, "OnJointBreak2D", managed::wrapper_of(j), 1);
}
static const bool g_joint_break_sink_registered = (physics2d::set_default_joint_break_sink(send_joint_break), true);

// The force and torque the joint applied in the last step, per second of it (Box2D's, at the step's inverse dt).
RADICAL_ICALL("UnityEngine.Joint2D::GetReactionForce_Injected(System.IntPtr,System.Single,UnityEngine.Vector2&)", void,
              joint2d_get_reaction_force_dt, (intptr_t self, float time_step, Vector2* ret)) {
    JointT* j = joint(self);
    b2Vec2 f = j && j->joint && time_step > 0 ? j->joint->GetReactionForce(1.0f / time_step) : b2Vec2{0, 0};
    if (ret) *ret = {f.x, f.y};
}
RADICAL_DIRECT_VOID2("UnityEngine.Joint2D::GetReactionForce_Injected(System.Single,UnityEngine.Vector2&)",
                     joint2d_get_reaction_force_dt_direct, joint2d_get_reaction_force_dt, float, Vector2*)
RADICAL_ICALL("UnityEngine.Joint2D::GetReactionTorque_Injected(System.IntPtr,System.Single)", float,
              joint2d_get_reaction_torque_dt, (intptr_t self, float time_step)) {
    JointT* j = joint(self);
    return j && j->joint && time_step > 0 ? j->joint->GetReactionTorque(1.0f / time_step) : 0.0f;
}
RADICAL_DIRECT_CALL1("UnityEngine.Joint2D::GetReactionTorque(System.Single)", float,
                     joint2d_get_reaction_torque_dt_direct, joint2d_get_reaction_torque_dt, float)
RADICAL_ICALL("UnityEngine.Joint2D::get_reactionForce_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              joint2d_get_reaction_force, (intptr_t self, Vector2* ret)) {
    joint2d_get_reaction_force_dt(self, player::state.fixed_delta_time, ret);
}
RADICAL_DIRECT_VOID1("UnityEngine.Joint2D::get_reactionForce_Injected(UnityEngine.Vector2&)",
                     joint2d_get_reaction_force_direct, joint2d_get_reaction_force, Vector2*)
RADICAL_ICALL("UnityEngine.Joint2D::get_reactionTorque_Injected(System.IntPtr)", float, joint2d_get_reaction_torque,
              (intptr_t self)) {
    return joint2d_get_reaction_torque_dt(self, player::state.fixed_delta_time);
}
RADICAL_DIRECT_GET("UnityEngine.Joint2D::get_reactionTorque()", float, joint2d_get_reaction_torque_direct,
                   joint2d_get_reaction_torque)

}  // namespace radical
