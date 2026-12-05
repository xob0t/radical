// The Collider2D properties an Animator can drive (anim::register_float_property), by their serialized names: games
// size and move attack hitboxes with animation curves. A write that changes the value bumps the collider's
// shape_version, and the next sync before the step rebuilds that collider's fixtures; an unchanged value (an animator
// writes every frame) costs nothing. m_Enabled goes through player::set_behaviour_enabled (animator.cpp).
#include "animation/animation.h"
#include "physics2d/physics2d.h"

namespace radical::physics2d {

namespace {

Collider2D* col(Component* c) { return static_cast<Collider2D*>(c); }

void set(Component* c, float& field, float v) {
    if (field == v) return;
    field = v;
    col(c)->changed();
}

void set_flag(Component* c, bool& field, float v) {
    const bool on = v > 0.5f;
    if (field == on) return;
    field = on;
    col(c)->changed();
}

#define COLLIDER_PROP(cls, name, field)                                                     \
    anim::register_float_property(                                                          \
        int32_t(ClassID::cls), name, [](Component* c) -> float { return col(c)->field; }, \
        [](Component* c, float v) { set(c, col(c)->field, v); })

#define COLLIDER_FLAG(cls, name, field)                                                                    \
    anim::register_float_property(                                                                         \
        int32_t(ClassID::cls), name, [](Component* c) -> float { return col(c)->field ? 1.0f : 0.0f; }, \
        [](Component* c, float v) { set_flag(c, col(c)->field, v); })

#define COMMON(cls)                                       \
    COLLIDER_PROP(cls, "m_Offset.x", offset.x);           \
    COLLIDER_PROP(cls, "m_Offset.y", offset.y);           \
    COLLIDER_PROP(cls, "m_Density", density);             \
    COLLIDER_FLAG(cls, "m_IsTrigger", is_trigger);        \
    COLLIDER_FLAG(cls, "m_UsedByEffector", used_by_effector)

const bool g_registered = [] {
    COMMON(BoxCollider2D);
    COLLIDER_PROP(BoxCollider2D, "m_Size.x", size.x);
    COLLIDER_PROP(BoxCollider2D, "m_Size.y", size.y);
    COLLIDER_PROP(BoxCollider2D, "m_EdgeRadius", edge_radius);
    COMMON(CapsuleCollider2D);
    COLLIDER_PROP(CapsuleCollider2D, "m_Size.x", size.x);
    COLLIDER_PROP(CapsuleCollider2D, "m_Size.y", size.y);
    COMMON(CircleCollider2D);
    COLLIDER_PROP(CircleCollider2D, "m_Radius", radius);
    COMMON(PolygonCollider2D);
    COMMON(EdgeCollider2D);
    COLLIDER_PROP(EdgeCollider2D, "m_EdgeRadius", edge_radius);
    COMMON(CompositeCollider2D);
    return true;
}();

}  // namespace

}  // namespace radical::physics2d
