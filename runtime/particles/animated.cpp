// The ParticleSystem module properties an Animator can drive (anim::register_float_property), by their
// serialized names (GenericBinding typeID = 198, customType = 27). Reads go through `cfg()` without breaking
// copy-on-write config sharing or allocating disabled OptionalBox modules; writes compare first and call
// `edit()` (cloning shared configs and bumping `geometry_version`) only when the value actually changes.
#include "animation/animation.h"
#include "particles/particles.h"

namespace radical::particles {

namespace {

ParticleSystem* ps_of(Component* c) { return static_cast<ParticleSystem*>(c); }

const SystemConfig& cfg_of(Component* c) {
    static const SystemConfig kDefault{};
    const ParticleSystem* ps = ps_of(c);
    return ps->config ? *ps->config : kDefault;
}

#define PS_FLOAT(name, expr)                                                                  \
    anim::register_float_property(                                                            \
        int32_t(ClassID::ParticleSystem), name,                                               \
        [](Component* c) -> float { return cfg_of(c).expr; },                                 \
        [](Component* c, float v) {                                                           \
            if (cfg_of(c).expr == v) return;                                                  \
            ps_of(c)->edit().expr = v;                                                        \
        },                                                                                    \
        true)

#define PS_BOOL(name, expr)                                                                   \
    anim::register_float_property(                                                            \
        int32_t(ClassID::ParticleSystem), name,                                               \
        [](Component* c) -> float { return cfg_of(c).expr ? 1.0f : 0.0f; },                   \
        [](Component* c, float v) {                                                           \
            const bool on = anim::float_to_bool(v);                                           \
            if (cfg_of(c).expr == on) return;                                                 \
            ps_of(c)->edit().expr = on;                                                       \
        },                                                                                    \
        true)

#define PS_OPT_FLOAT(name, box, field)                                                        \
    anim::register_float_property(                                                            \
        int32_t(ClassID::ParticleSystem), name,                                               \
        [](Component* c) -> float { return cfg_of(c).box.get().field; },                      \
        [](Component* c, float v) {                                                           \
            if (cfg_of(c).box.get().field == v) return;                                       \
            ps_of(c)->edit().box.ensure().field = v;                                          \
        },                                                                                    \
        true)

#define PS_OPT_BOOL(name, box, field)                                                         \
    anim::register_float_property(                                                            \
        int32_t(ClassID::ParticleSystem), name,                                               \
        [](Component* c) -> float { return cfg_of(c).box.get().field ? 1.0f : 0.0f; },        \
        [](Component* c, float v) {                                                           \
            const bool on = anim::float_to_bool(v);                                           \
            if (cfg_of(c).box.get().field == on) return;                                      \
            ps_of(c)->edit().box.ensure().field = on;                                         \
        },                                                                                    \
        true)

const bool g_registered = [] {
    // Top-level MainModule fields serialized directly on ParticleSystem.
    PS_FLOAT("lengthInSec", main.duration);
    PS_FLOAT("simulationSpeed", main.simulation_speed);
    PS_BOOL("looping", main.looping);
    PS_FLOAT("startDelay.scalar", main.start_delay.scalar);
    PS_FLOAT("startDelay.minScalar", main.start_delay.min_scalar);

    // InitialModule.
    PS_FLOAT("InitialModule.startLifetime.scalar", main.start_lifetime.scalar);
    PS_FLOAT("InitialModule.startLifetime.minScalar", main.start_lifetime.min_scalar);
    PS_FLOAT("InitialModule.startSpeed.scalar", main.start_speed.scalar);
    PS_FLOAT("InitialModule.startSpeed.minScalar", main.start_speed.min_scalar);
    PS_FLOAT("InitialModule.startSize.scalar", main.start_size.scalar);
    PS_FLOAT("InitialModule.startSize.minScalar", main.start_size.min_scalar);
    PS_FLOAT("InitialModule.startSizeX.scalar", main.start_size.scalar);
    PS_FLOAT("InitialModule.startSizeX.minScalar", main.start_size.min_scalar);
    PS_FLOAT("InitialModule.startSizeY.scalar", main.start_size_y.scalar);
    PS_FLOAT("InitialModule.startSizeY.minScalar", main.start_size_y.min_scalar);
    PS_FLOAT("InitialModule.startSizeZ.scalar", main.start_size_z.scalar);
    PS_FLOAT("InitialModule.startSizeZ.minScalar", main.start_size_z.min_scalar);
    PS_FLOAT("InitialModule.startRotation.scalar", main.start_rotation.scalar);
    PS_FLOAT("InitialModule.startRotation.minScalar", main.start_rotation.min_scalar);
    PS_FLOAT("InitialModule.startRotationX.scalar", main.start_rotation_x.scalar);
    PS_FLOAT("InitialModule.startRotationX.minScalar", main.start_rotation_x.min_scalar);
    PS_FLOAT("InitialModule.startRotationY.scalar", main.start_rotation_y.scalar);
    PS_FLOAT("InitialModule.startRotationY.minScalar", main.start_rotation_y.min_scalar);
    PS_FLOAT("InitialModule.startColor.maxColor.r", main.start_color.max_color.r);
    PS_FLOAT("InitialModule.startColor.maxColor.g", main.start_color.max_color.g);
    PS_FLOAT("InitialModule.startColor.maxColor.b", main.start_color.max_color.b);
    PS_FLOAT("InitialModule.startColor.maxColor.a", main.start_color.max_color.a);
    PS_FLOAT("InitialModule.startColor.minColor.r", main.start_color.min_color.r);
    PS_FLOAT("InitialModule.startColor.minColor.g", main.start_color.min_color.g);
    PS_FLOAT("InitialModule.startColor.minColor.b", main.start_color.min_color.b);
    PS_FLOAT("InitialModule.startColor.minColor.a", main.start_color.min_color.a);
    PS_FLOAT("InitialModule.gravityModifier.scalar", main.gravity_modifier.scalar);
    PS_FLOAT("InitialModule.gravityModifier.minScalar", main.gravity_modifier.min_scalar);

    // EmissionModule.
    PS_BOOL("EmissionModule.enabled", emission.enabled);
    PS_FLOAT("EmissionModule.rateOverTime.scalar", emission.rate_over_time.scalar);
    PS_FLOAT("EmissionModule.rateOverTime.minScalar", emission.rate_over_time.min_scalar);
    PS_FLOAT("EmissionModule.rateOverDistance.scalar", emission.rate_over_distance.scalar);
    PS_FLOAT("EmissionModule.rateOverDistance.minScalar", emission.rate_over_distance.min_scalar);
    PS_FLOAT("EmissionModule.rate.scalar", emission.rate_over_time.scalar);

    // ShapeModule.
    PS_BOOL("ShapeModule.enabled", shape.enabled);
    PS_FLOAT("ShapeModule.radius.value", shape.radius.value);
    PS_FLOAT("ShapeModule.radius", shape.radius.value);
    PS_FLOAT("ShapeModule.m_Position.x", shape.position.x);
    PS_FLOAT("ShapeModule.m_Position.y", shape.position.y);
    PS_FLOAT("ShapeModule.m_Position.z", shape.position.z);
    PS_FLOAT("ShapeModule.m_Scale.x", shape.scale.x);
    PS_FLOAT("ShapeModule.m_Scale.y", shape.scale.y);
    PS_FLOAT("ShapeModule.m_Scale.z", shape.scale.z);
    PS_FLOAT("ShapeModule.m_Rotation.x", shape.rotation.x);
    PS_FLOAT("ShapeModule.m_Rotation.y", shape.rotation.y);
    PS_FLOAT("ShapeModule.m_Rotation.z", shape.rotation.z);
    PS_FLOAT("ShapeModule.angle", shape.angle);
    PS_FLOAT("ShapeModule.length", shape.length);
    PS_FLOAT("ShapeModule.arc.value", shape.arc.value);
    PS_FLOAT("ShapeModule.arc", shape.arc.value);
    PS_FLOAT("ShapeModule.radiusThickness", shape.radius_thickness);
    PS_FLOAT("ShapeModule.donutRadius", shape.donut_radius);
    PS_FLOAT("ShapeModule.boxThickness.x", shape.box_thickness.x);
    PS_FLOAT("ShapeModule.boxThickness.y", shape.box_thickness.y);
    PS_FLOAT("ShapeModule.boxThickness.z", shape.box_thickness.z);
    PS_FLOAT("ShapeModule.randomDirectionAmount", shape.random_direction);
    PS_FLOAT("ShapeModule.sphericalDirectionAmount", shape.spherical_direction);
    PS_FLOAT("ShapeModule.randomPositionAmount", shape.random_position);
    PS_FLOAT("ShapeModule.m_MeshNormalOffset", shape.mesh_normal_offset);

    // VelocityModule.
    PS_OPT_BOOL("VelocityModule.enabled", velocity, enabled);
    PS_OPT_FLOAT("VelocityModule.x.scalar", velocity, x.scalar);
    PS_OPT_FLOAT("VelocityModule.x.minScalar", velocity, x.min_scalar);
    PS_OPT_FLOAT("VelocityModule.y.scalar", velocity, y.scalar);
    PS_OPT_FLOAT("VelocityModule.y.minScalar", velocity, y.min_scalar);
    PS_OPT_FLOAT("VelocityModule.z.scalar", velocity, z.scalar);
    PS_OPT_FLOAT("VelocityModule.z.minScalar", velocity, z.min_scalar);
    PS_OPT_FLOAT("VelocityModule.orbitalX.scalar", velocity, orbital_x.scalar);
    PS_OPT_FLOAT("VelocityModule.orbitalY.scalar", velocity, orbital_y.scalar);
    PS_OPT_FLOAT("VelocityModule.orbitalZ.scalar", velocity, orbital_z.scalar);
    PS_OPT_FLOAT("VelocityModule.orbitalOffsetX.scalar", velocity, offset_x.scalar);
    PS_OPT_FLOAT("VelocityModule.orbitalOffsetY.scalar", velocity, offset_y.scalar);
    PS_OPT_FLOAT("VelocityModule.orbitalOffsetZ.scalar", velocity, offset_z.scalar);
    PS_OPT_FLOAT("VelocityModule.radial.scalar", velocity, radial.scalar);
    PS_OPT_FLOAT("VelocityModule.speedModifier.scalar", velocity, speed_modifier.scalar);
    PS_OPT_FLOAT("VelocityModule.speedModifier.minScalar", velocity, speed_modifier.min_scalar);

    // ClampVelocityModule (LimitVelocityOverLifetime).
    PS_OPT_BOOL("ClampVelocityModule.enabled", limit_velocity, enabled);
    PS_OPT_FLOAT("ClampVelocityModule.x.scalar", limit_velocity, x.scalar);
    PS_OPT_FLOAT("ClampVelocityModule.y.scalar", limit_velocity, y.scalar);
    PS_OPT_FLOAT("ClampVelocityModule.z.scalar", limit_velocity, z.scalar);
    PS_OPT_FLOAT("ClampVelocityModule.magnitude.scalar", limit_velocity, magnitude.scalar);
    PS_OPT_FLOAT("ClampVelocityModule.drag.scalar", limit_velocity, drag.scalar);
    PS_OPT_FLOAT("ClampVelocityModule.dampen", limit_velocity, dampen);

    // ForceModule.
    PS_OPT_BOOL("ForceModule.enabled", force, enabled);
    PS_OPT_FLOAT("ForceModule.x.scalar", force, x.scalar);
    PS_OPT_FLOAT("ForceModule.y.scalar", force, y.scalar);
    PS_OPT_FLOAT("ForceModule.z.scalar", force, z.scalar);

    // InheritVelocityModule.
    PS_OPT_BOOL("InheritVelocityModule.enabled", inherit_velocity, enabled);
    PS_OPT_FLOAT("InheritVelocityModule.m_Curve.scalar", inherit_velocity, curve.scalar);

    // ColorModule & ColorBySpeedModule.
    PS_OPT_BOOL("ColorModule.enabled", color, enabled);
    PS_OPT_BOOL("ColorBySpeedModule.enabled", color_by_speed, enabled);

    // SizeModule & SizeBySpeedModule.
    PS_OPT_BOOL("SizeModule.enabled", size, enabled);
    PS_OPT_FLOAT("SizeModule.curve.scalar", size, x.scalar);
    PS_OPT_FLOAT("SizeModule.y.scalar", size, y.scalar);
    PS_OPT_FLOAT("SizeModule.z.scalar", size, z.scalar);
    PS_OPT_BOOL("SizeBySpeedModule.enabled", size_by_speed, enabled);

    // RotationModule & RotationBySpeedModule.
    PS_OPT_BOOL("RotationModule.enabled", rotation, enabled);
    PS_OPT_FLOAT("RotationModule.x.scalar", rotation, x.scalar);
    PS_OPT_FLOAT("RotationModule.y.scalar", rotation, y.scalar);
    PS_OPT_FLOAT("RotationModule.curve.scalar", rotation, z.scalar);
    PS_OPT_BOOL("RotationBySpeedModule.enabled", rotation_by_speed, enabled);

    // NoiseModule.
    PS_OPT_BOOL("NoiseModule.enabled", noise, enabled);
    PS_OPT_FLOAT("NoiseModule.strength.scalar", noise, strength.scalar);
    PS_OPT_FLOAT("NoiseModule.strength.minScalar", noise, strength.min_scalar);
    PS_OPT_FLOAT("NoiseModule.strengthY.scalar", noise, strength_y.scalar);
    PS_OPT_FLOAT("NoiseModule.strengthZ.scalar", noise, strength_z.scalar);
    PS_OPT_FLOAT("NoiseModule.frequency", noise, frequency);
    PS_OPT_FLOAT("NoiseModule.scrollSpeed.scalar", noise, scroll_speed.scalar);
    PS_OPT_FLOAT("NoiseModule.positionAmount.scalar", noise, position_amount.scalar);
    PS_OPT_FLOAT("NoiseModule.rotationAmount.scalar", noise, rotation_amount.scalar);
    PS_OPT_FLOAT("NoiseModule.sizeAmount.scalar", noise, size_amount.scalar);

    // UVModule (TextureSheetAnimation).
    PS_OPT_BOOL("UVModule.enabled", texture_sheet, enabled);
    PS_OPT_FLOAT("UVModule.fps", texture_sheet, fps);
    PS_OPT_FLOAT("UVModule.cycles", texture_sheet, cycles);
    PS_OPT_FLOAT("UVModule.frameOverTime.scalar", texture_sheet, frame_over_time.scalar);
    PS_OPT_FLOAT("UVModule.startFrame.scalar", texture_sheet, start_frame.scalar);

    // SubModule, CollisionModule, TriggerModule & TrailModule.
    PS_OPT_BOOL("SubModule.enabled", sub_emitters, enabled);
    PS_OPT_BOOL("CollisionModule.enabled", collision, enabled);
    PS_OPT_FLOAT("CollisionModule.radiusScale", collision, radius_scale);
    PS_OPT_BOOL("TriggerModule.enabled", trigger, enabled);
    PS_OPT_FLOAT("TriggerModule.radiusScale", trigger, radius_scale);
    PS_BOOL("TrailModule.enabled", trails_enabled);

    return true;
}();

#undef PS_FLOAT
#undef PS_BOOL
#undef PS_OPT_FLOAT
#undef PS_OPT_BOOL

}  // namespace

}  // namespace radical::particles
