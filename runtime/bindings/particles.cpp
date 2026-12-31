// UnityEngine.ParticleSystemModule icalls: thin adapters over runtime/particles for Unity 6000.3 and
// Unity 2020 (playback, particle arrays and main module settings).
//
// Marshalling, as Unity 6's bindings do it:
// - the ParticleSystem comes in as IntPtr (m_CachedPtr); module structs (MainModule, EmissionModule, ...) come in by
//   reference, and their only field is the managed ParticleSystem;
// - MinMaxCurve and MinMaxGradient cross as their Blittable forms: curves as native AnimationCurve handles (read
//   on set; a getter returns the mode and constants, and curves only for curve modes, as per-ParticleSystem cached
//   native handles refreshed from Curve::keys since the managed AnimationCurve does not own them), gradients as native
//   Gradient pointers (not modelled: colours only);
// - Particle[] arrays arrive as a BlittableArrayWrapper over the array, written and read in place.
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstring>

#include "bindings/direct.h"
#include "bindings/managed_list.h"
#include "bindings/marshal.h"
#include "core/gradient.h"
#include "core/log.h"
#include "particles/particles.h"
#include "player/active.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/objects.h"
#include "render/sprite.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

namespace radical {

namespace {

using namespace particles;
using managed::BlittableArrayWrapper;

// A module struct: { ParticleSystem m_ParticleSystem; }.
using ModuleRef = Il2CppObject*;

// Reads in Awake must leave pending systems in their original play order. Only a mutation needs playback
// initialized here, before it changes the system or its configuration.
ParticleSystem* sys(intptr_t self) { return object_cast<ParticleSystem>(self); }
ParticleSystem* sys(const ModuleRef* m) { return m && *m ? sys(managed::cached_ptr(*m)) : nullptr; }

ParticleSystem* prepare_write(ParticleSystem* ps, bool flush = true) {
    if (ps && !ps->deactivation_depth) reconcile(ps);
    if (ps && flush && ps->culled_elapsed_time > 0.0f) flush_culled_catchup(ps);
    return ps;
}

template <class T>
ParticleSystem* for_write(T self) {
    return prepare_write(sys(self));
}

inline ParticleSystem* for_inspect(intptr_t self) {
    ParticleSystem* ps = sys(self);
    if (ps && ps->culled_elapsed_time > 0.0f) flush_culled_catchup(ps);
    return ps;
}

// Find a nested module struct under UnityEngine.ParticleSystem (e.g. "ShapeModule", "MainModule").
// il2cpp_class_from_name only indexes top-level types, so scan the ParticleSystem image by declaring_type.
Il2CppClass* find_particle_module_class(const char* nested_name) {
    if (!nested_name) return nullptr;
    if (il2cpp::il2cpp_class_get_image && il2cpp::il2cpp_image_get_class_count && il2cpp::il2cpp_image_get_class &&
        il2cpp::il2cpp_class_get_declaring_type && il2cpp::il2cpp_class_get_name) {
        Il2CppClass* ps_class = managed::find_class("UnityEngine", "ParticleSystem");
        const Il2CppImage* img = ps_class ? il2cpp::il2cpp_class_get_image(ps_class) : nullptr;
        if (img) {
            const size_t n = il2cpp::il2cpp_image_get_class_count(img);
            for (size_t i = 0; i < n; ++i) {
                auto* c = const_cast<Il2CppClass*>(il2cpp::il2cpp_image_get_class(img, i));
                if (c && il2cpp::il2cpp_class_get_declaring_type(c) == ps_class) {
                    const char* cname = il2cpp::il2cpp_class_get_name(c);
                    if (cname && std::strcmp(cname, nested_name) == 0) return c;
                }
            }
        }
    }
    return managed::find_class("UnityEngine", (std::string("ParticleSystem/") + nested_name).c_str());
}

// The signature used for icall lookup omits the return type. Unity 2020-2022 module *_Injected
// object getters return a managed wrapper directly (IL2CPP_TYPE_CLASS), whereas Unity 6 returns an
// IntPtr GCHandle (IL2CPP_TYPE_I) for UnmarshalUnityObject.
bool module_getter_returns_wrapper(const char* module_name, const char* method_name, int argc) {
    if (!il2cpp::il2cpp_class_get_method_from_name || !il2cpp::il2cpp_method_get_return_type ||
        !il2cpp::il2cpp_type_get_type) {
        return false;
    }
    Il2CppClass* k = find_particle_module_class(module_name);
    const MethodInfo* m = k ? il2cpp::il2cpp_class_get_method_from_name(k, method_name, argc) : nullptr;
    if (!m) return false;
    const Il2CppType* ret = il2cpp::il2cpp_method_get_return_type(m);
    return ret && il2cpp::il2cpp_type_get_type(ret) == IL2CPP_TYPE_CLASS;
}

intptr_t return_module_object(Object* obj, bool direct_wrapper) {
    if (!obj) return 0;
    if (direct_wrapper) return reinterpret_cast<intptr_t>(managed::wrapper_of(obj));
    return managed::return_object(obj);
}

// UnityEngine.ParticleSystem.MinMaxCurveBlittable.
struct MinMaxCurveBlittable {
    int32_t mode;
    float curve_multiplier;
    intptr_t curve_min, curve_max;
    float constant_min, constant_max;
};
static_assert(offsetof(MinMaxCurveBlittable, mode) == 0);
static_assert(offsetof(MinMaxCurveBlittable, curve_multiplier) == 4);
static_assert(offsetof(MinMaxCurveBlittable, curve_min) == 8);
static_assert(offsetof(MinMaxCurveBlittable, curve_max) == 8 + sizeof(intptr_t));
static_assert(offsetof(MinMaxCurveBlittable, constant_min) == 8 + 2 * sizeof(intptr_t));
static_assert(offsetof(MinMaxCurveBlittable, constant_max) == 12 + 2 * sizeof(intptr_t));

// UnityEngine.ParticleSystem.MinMaxGradientBlittable.
struct MinMaxGradientBlittable {
    int32_t mode;
    intptr_t gradient_min, gradient_max;
    Color color_min, color_max;
};
static_assert(offsetof(MinMaxGradientBlittable, mode) == 0);
static_assert(offsetof(MinMaxGradientBlittable, gradient_min) == alignof(intptr_t));
static_assert(offsetof(MinMaxGradientBlittable, gradient_max) == alignof(intptr_t) + sizeof(intptr_t));
static_assert(offsetof(MinMaxGradientBlittable, color_min) == alignof(intptr_t) + 2 * sizeof(intptr_t));
static_assert(offsetof(MinMaxGradientBlittable, color_max) == alignof(intptr_t) + 2 * sizeof(intptr_t) + 16);

// Unity 2020 UnityEngine.ParticleSystem.MinMaxCurve: holds managed AnimationCurve* references.
struct ManagedMinMaxCurve {
    int32_t mode;
    float curve_multiplier;
    Il2CppObject* curve_min;
    Il2CppObject* curve_max;
    float constant_min;
    float constant_max;
};
static_assert(sizeof(ManagedMinMaxCurve) == (sizeof(void*) == 8 ? 32 : 24),
              "Unity 2020 ParticleSystem.MinMaxCurve layout");

// Unity 2020 UnityEngine.ParticleSystem.MinMaxGradient: holds managed Gradient* references.
struct ManagedMinMaxGradient {
    int32_t mode;
    Il2CppObject* gradient_min;
    Il2CppObject* gradient_max;
    Color color_min;
    Color color_max;
};
static_assert(sizeof(ManagedMinMaxGradient) == (sizeof(void*) == 8 ? 56 : 44),
              "Unity 2020 ParticleSystem.MinMaxGradient layout");

// UnityEngine.ParticleCollisionEvent layout.
struct ManagedParticleCollisionEvent {
    Vector3 intersection;
    Vector3 normal;
    Vector3 velocity;
    int32_t collider_instance_id;
};
static_assert(sizeof(ManagedParticleCollisionEvent) == 40, "UnityEngine.ParticleCollisionEvent layout");

// UnityEngine.ParticleSystem.Particle.
struct ManagedParticle {
    Vector3 position, velocity, animated_velocity, initial_velocity, axis_of_rotation, rotation, angular_velocity,
        start_size;
    uint32_t start_color;  // Color32
    uint32_t random_seed, parent_random_seed;
    float lifetime, start_lifetime;
    int32_t mesh_index;
    float emit_accumulator0, emit_accumulator1;
    uint32_t flags;
};
static_assert(sizeof(ManagedParticle) == 132, "UnityEngine.ParticleSystem.Particle layout");

// UnityEngine.ParticleSystem.EmitParams.
struct ManagedEmitParams {
    ManagedParticle particle;
    uint8_t position_set;
    uint8_t velocity_set;
    uint8_t axis_of_rotation_set;
    uint8_t rotation_set;
    uint8_t angular_velocity_set;
    uint8_t start_size_set;
    uint8_t start_color_set;
    uint8_t random_seed_set;
    uint8_t start_lifetime_set;
    uint8_t mesh_index_set;
    uint8_t apply_shape_to_position;
};
static_assert(sizeof(ManagedEmitParams) == 144, "UnityEngine.ParticleSystem.EmitParams layout");
static_assert(offsetof(ManagedEmitParams, position_set) == 132);
static_assert(offsetof(ManagedEmitParams, apply_shape_to_position) == 142);

// UnityEngine.ParticleSystem.Burst.
struct ManagedBurst {
    float time;
    MinMaxCurveBlittable count;
    int32_t repeat_count;
    float repeat_interval;
    float inv_probability;
};
static_assert(offsetof(ManagedBurst, time) == 0);
static_assert(offsetof(ManagedBurst, count) == alignof(MinMaxCurveBlittable));
static_assert(offsetof(ManagedBurst, repeat_count) == alignof(MinMaxCurveBlittable) + sizeof(MinMaxCurveBlittable));
static_assert(offsetof(ManagedBurst, repeat_interval) == offsetof(ManagedBurst, repeat_count) + 4);
static_assert(offsetof(ManagedBurst, inv_probability) == offsetof(ManagedBurst, repeat_interval) + 4);

// Per-ParticleSystem curve handle cache slots (max at base, min at base + 1).
enum CurveSlotBase : uint32_t {
    kSlotStartDelay = 0,
    kSlotStartLifetime = 2,
    kSlotStartSpeed = 4,
    kSlotStartSize = 6,
    kSlotStartSizeY = 8,
    kSlotStartSizeZ = 10,
    kSlotStartRotation = 12,
    kSlotStartRotationX = 14,
    kSlotStartRotationY = 16,
    kSlotGravityModifier = 18,
    kSlotRateOverTime = 20,
    kSlotRateOverDistance = 22,
    kSlotVelX = 24,
    kSlotVelY = 26,
    kSlotVelZ = 28,
    kSlotVelOrbX = 30,
    kSlotVelOrbY = 32,
    kSlotVelOrbZ = 34,
    kSlotVelOffX = 36,
    kSlotVelOffY = 38,
    kSlotVelOffZ = 40,
    kSlotVelRadial = 42,
    kSlotVelSpeedMod = 44,
    kSlotLimMag = 46,
    kSlotLimX = 48,
    kSlotLimY = 50,
    kSlotLimZ = 52,
    kSlotLimDrag = 54,
    kSlotForceX = 56,
    kSlotForceY = 58,
    kSlotForceZ = 60,
    kSlotInheritCurve = 62,
    kSlotSizeX = 64,
    kSlotSizeY = 66,
    kSlotSizeZ = 68,
    kSlotSizeSpeedX = 70,
    kSlotSizeSpeedY = 72,
    kSlotSizeSpeedZ = 74,
    kSlotRotX = 76,
    kSlotRotY = 78,
    kSlotRotZ = 80,
    kSlotRotSpeedX = 82,
    kSlotRotSpeedY = 84,
    kSlotRotSpeedZ = 86,
    kSlotColDampen = 88,
    kSlotColBounce = 90,
    kSlotColLifetimeLoss = 92,
    kSlotBurstBase = 128,
};

// Per-ParticleSystem gradient handle cache slots (max at base, min at base + 1).
enum GradientSlotBase : uint32_t {
    kGradSlotStartColor = 0,
    kGradSlotColorOverLifetime = 2,
    kGradSlotColorBySpeed = 4,
};

void copy_from_native_gradient(const NativeGradient& ng, particles::Gradient& out) {
    out.mode = uint8_t(std::clamp(ng.mode, 0, 2));
    out.color_count = std::clamp<uint8_t>(ng.color_count, 1, 8);
    out.alpha_count = std::clamp<uint8_t>(ng.alpha_count, 1, 8);
    for (int i = 0; i < out.color_count; ++i) {
        out.colors[i] = ng.colors[i];
        out.color_times[i] = ng.color_times[i];
    }
    for (int i = 0; i < out.alpha_count; ++i) {
        out.alphas[i] = ng.alphas[i];
        out.alpha_times[i] = ng.alpha_times[i];
    }
}

void to_blittable_gradient(const ParticleSystem& ps, uint32_t slot_base, const MinMaxGradient& g,
                           MinMaxGradientBlittable* out) {
    if (!out) return;
    out->mode = g.mode;
    out->color_min = g.min_color;
    out->color_max = g.max_color;
    out->gradient_min = g.mode == kTwoGradients ? ps.cached_gradient_handle(slot_base + 1, g.min_gradient()) : 0;
    out->gradient_max = (g.mode == kGradient || g.mode == kTwoGradients || g.mode == kRandomColor)
                            ? ps.cached_gradient_handle(slot_base, g.max_gradient())
                            : 0;
}

void from_blittable_gradient(ParticleSystem* ps, uint32_t slot_base, const MinMaxGradientBlittable* in,
                             MinMaxGradient& g) {
    if (!in) return;
    const uint8_t mode = uint8_t(in->mode);
    if (mode == kColor || mode == kTwoColors) {
        g.mode = mode;
        g.min_color = in->color_min;
        g.max_color = in->color_max;
        g.gradients.reset();
        if (ps) {
            ps->release_cached_gradient_handle(slot_base);
            ps->release_cached_gradient_handle(slot_base + 1);
        }
        return;
    }
    NativeGradient max_ng, min_ng;
    const bool has_max = in->gradient_max && copy_gradient(in->gradient_max, max_ng);
    const bool has_min = (mode == kTwoGradients) && in->gradient_min && copy_gradient(in->gradient_min, min_ng);
    g.mode = mode;
    g.min_color = in->color_min;
    g.max_color = in->color_max;
    if (has_max) {
        copy_from_native_gradient(max_ng, g.edit_max_gradient());
    } else {
        g.edit_max_gradient() = particles::Gradient{};
    }
    if (mode == kTwoGradients) {
        if (has_min) {
            copy_from_native_gradient(min_ng, g.edit_min_gradient());
        } else {
            g.edit_min_gradient() = particles::Gradient{};
        }
        if (ps) {
            ps->sync_cached_gradient_handle(slot_base, g.max_gradient());
            ps->sync_cached_gradient_handle(slot_base + 1, g.min_gradient());
        }
    } else {
        if (g.gradients) g.gradients.ensure().min_gradient.reset();
        if (ps) {
            ps->sync_cached_gradient_handle(slot_base, g.max_gradient());
            ps->release_cached_gradient_handle(slot_base + 1);
        }
    }
}

Particle particle_from_managed(const ManagedParticle& m) {
    Particle p{};
    p.position = m.position;
    p.velocity = m.velocity;
    p.animated_velocity = m.animated_velocity;
    p.start_size = m.start_size;
    p.rotation = m.rotation;
    p.angular_velocity = m.angular_velocity;
    p.lifetime = m.lifetime;
    p.start_lifetime = m.start_lifetime > 0.0f ? m.start_lifetime : std::max(m.lifetime, 1e-4f);
    p.start_color = m.start_color;
    p.seed = m.random_seed;
    p.fresh = false;
    p.trigger_inside = false;
    return p;
}

void particle_to_managed(const Particle& p, ManagedParticle& m) {
    std::memset(&m, 0, sizeof m);
    m.position = p.position;
    m.velocity = p.velocity;
    m.animated_velocity = p.animated_velocity;
    m.initial_velocity = p.velocity;
    m.axis_of_rotation = {0, 0, 1};
    m.rotation = p.rotation;
    m.angular_velocity = p.angular_velocity;
    m.start_size = p.start_size;
    m.start_color = p.start_color;
    m.random_seed = p.seed;
    m.lifetime = p.lifetime;
    m.start_lifetime = p.start_lifetime;
}

void to_blittable(const ParticleSystem& ps, uint32_t slot_base, const MinMaxCurve& c, MinMaxCurveBlittable* out) {
    if (!out) return;
    out->mode = c.mode;
    out->curve_multiplier = c.scalar;
    out->constant_min = c.min_scalar;
    out->constant_max = c.scalar;
    out->curve_min = c.mode == kTwoCurves ? ps.cached_curve_handle(slot_base + 1, c.min_curve()) : 0;
    out->curve_max =
        (c.mode == kCurve || c.mode == kTwoCurves) ? ps.cached_curve_handle(slot_base, c.max_curve()) : 0;
}

std::vector<NativeKeyframe> read_native_curve_keys(intptr_t handle) {
    std::shared_ptr<NativeAnimationCurve> nc = acquire_animation_curve(handle);
    if (!nc) return {};
    std::lock_guard<NativeAnimationCurve::Mutex> lock(nc->mutex);
    return nc->keys;
}

void from_blittable(ParticleSystem* ps, uint32_t slot_base, const MinMaxCurveBlittable* in, MinMaxCurve& c) {
    if (!in) return;
    const uint8_t mode = uint8_t(in->mode);
    switch (mode) {
        case kConstant:
            c.mode = mode;
            c.scalar = in->constant_max;
            c.curves.reset();
            if (ps) {
                ps->release_cached_curve_handle(slot_base);
                ps->release_cached_curve_handle(slot_base + 1);
            }
            break;
        case kTwoConstants:
            c.mode = mode;
            c.scalar = in->constant_max;
            c.min_scalar = in->constant_min;
            c.curves.reset();
            if (ps) {
                ps->release_cached_curve_handle(slot_base);
                ps->release_cached_curve_handle(slot_base + 1);
            }
            break;
        default: {
            // Snapshot both input curves before mutating either destination so aliased/swapped handles stay intact.
            std::vector<NativeKeyframe> max_keys = read_native_curve_keys(in->curve_max);
            std::vector<NativeKeyframe> min_keys;
            if (mode == kTwoCurves) min_keys = read_native_curve_keys(in->curve_min);
            c.mode = mode;
            c.scalar = in->curve_multiplier;
            c.edit_max_curve().set_keys(std::move(max_keys));
            if (mode == kTwoCurves) {
                c.edit_min_curve().set_keys(std::move(min_keys));
                if (ps) {
                    ps->sync_cached_curve_handle(slot_base, c.max_curve());
                    ps->sync_cached_curve_handle(slot_base + 1, c.min_curve());
                }
            } else {
                if (c.curves) c.curves.ensure().min_curve.reset();
                if (ps) {
                    ps->sync_cached_curve_handle(slot_base, c.max_curve());
                    ps->release_cached_curve_handle(slot_base + 1);
                }
            }
            break;
        }
    }
}

// The xxxMultiplier properties: the constant, or the curve's multiplier; with two constants both scale.
float multiplier(const MinMaxCurve& c) { return c.scalar; }
void set_multiplier(MinMaxCurve& c, float v) {
    if (c.mode == kTwoConstants && c.scalar != 0) c.min_scalar *= v / c.scalar;
    c.scalar = v;
}

intptr_t managed_ptr_field(Il2CppObject* obj) {
    if (!obj) return 0;
    intptr_t ptr = 0;
    managed::instance_field(obj, "m_Ptr", &ptr);
    return ptr;
}

Il2CppObject* make_managed_animation_curve(const Curve& curve) {
    Il2CppClass* klass = managed::find_class("UnityEngine", "AnimationCurve");
    if (!klass) return nullptr;
    FieldInfo* field = il2cpp::il2cpp_class_get_field_from_name(klass, "m_Ptr");
    if (!field) return nullptr;
    Il2CppObject* obj = il2cpp::il2cpp_object_new(klass);
    if (!obj) return nullptr;
    const intptr_t handle = create_animation_curve(curve.keys.empty() ? nullptr : curve.keys.data(), curve.keys.size());
    std::memcpy(reinterpret_cast<uint8_t*>(obj) + il2cpp::il2cpp_field_get_offset(field), &handle, sizeof(handle));
    return obj;
}

void to_managed_curve(const MinMaxCurve& c, ManagedMinMaxCurve* out) {
    if (!out) return;
    std::memset(out, 0, sizeof *out);
    out->mode = c.mode;
    out->curve_multiplier = c.scalar;
    out->constant_min = c.min_scalar;
    out->constant_max = c.scalar;
    if (c.mode == kCurve || c.mode == kTwoCurves) out->curve_max = make_managed_animation_curve(c.max_curve());
    if (c.mode == kTwoCurves) out->curve_min = make_managed_animation_curve(c.min_curve());
}

void from_managed_curve(ParticleSystem* ps, uint32_t slot_base, const ManagedMinMaxCurve* in, MinMaxCurve& c) {
    if (!in) return;
    MinMaxCurveBlittable b{};
    b.mode = in->mode;
    b.curve_multiplier = in->curve_multiplier;
    b.curve_min = managed_ptr_field(in->curve_min);
    b.curve_max = managed_ptr_field(in->curve_max);
    b.constant_min = in->constant_min;
    b.constant_max = in->constant_max;
    from_blittable(ps, slot_base, &b, c);
}

void native_to_particle_gradient(const NativeGradient& src, Gradient& dst) {
    dst.color_count = std::clamp<uint8_t>(src.color_count, 1, 8);
    dst.alpha_count = std::clamp<uint8_t>(src.alpha_count, 1, 8);
    dst.mode = uint8_t(std::clamp(src.mode, 0, 2));
    for (int i = 0; i < 8; ++i) {
        dst.colors[i] = src.colors[i];
        dst.color_times[i] = src.color_times[i];
        dst.alphas[i] = src.alphas[i];
        dst.alpha_times[i] = src.alpha_times[i];
    }
}

NativeGradient particle_to_native_gradient(const Gradient& src) {
    NativeGradient dst;
    dst.color_count = std::clamp<uint8_t>(src.color_count, 1, 8);
    dst.alpha_count = std::clamp<uint8_t>(src.alpha_count, 1, 8);
    dst.mode = int32_t(src.mode);
    for (int i = 0; i < 8; ++i) {
        dst.colors[i] = src.colors[i];
        dst.color_times[i] = src.color_times[i];
        dst.alphas[i] = src.alphas[i];
        dst.alpha_times[i] = src.alpha_times[i];
    }
    return dst;
}

Il2CppObject* make_managed_gradient(const Gradient& grad) {
    Il2CppClass* klass = managed::find_class("UnityEngine", "Gradient");
    if (!klass) return nullptr;
    FieldInfo* field = il2cpp::il2cpp_class_get_field_from_name(klass, "m_Ptr");
    if (!field) return nullptr;
    Il2CppObject* obj = il2cpp::il2cpp_object_new(klass);
    if (!obj) return nullptr;
    const intptr_t handle = create_gradient(particle_to_native_gradient(grad));
    std::memcpy(reinterpret_cast<uint8_t*>(obj) + il2cpp::il2cpp_field_get_offset(field), &handle, sizeof(handle));
    return obj;
}

void to_managed_gradient(const MinMaxGradient& g, ManagedMinMaxGradient* out) {
    if (!out) return;
    std::memset(out, 0, sizeof *out);
    out->mode = g.mode;
    out->color_min = g.min_color;
    out->color_max = g.max_color;
    if (g.mode == kGradient || g.mode == kTwoGradients || g.mode == kRandomColor)
        out->gradient_max = make_managed_gradient(g.max_gradient());
    if (g.mode == kTwoGradients) out->gradient_min = make_managed_gradient(g.min_gradient());
}

void from_managed_gradient(const ManagedMinMaxGradient* in, MinMaxGradient& g) {
    if (!in) return;
    const uint8_t mode = uint8_t(in->mode);
    g.mode = mode;
    g.min_color = in->color_min;
    g.max_color = in->color_max;
    if (mode == kGradient || mode == kTwoGradients || mode == kRandomColor) {
        NativeGradient ng_max, ng_min;
        const bool has_max = copy_gradient(managed_ptr_field(in->gradient_max), ng_max);
        const bool has_min = mode == kTwoGradients && copy_gradient(managed_ptr_field(in->gradient_min), ng_min);
        if (has_max) {
            native_to_particle_gradient(ng_max, g.edit_max_gradient());
        } else {
            g.edit_max_gradient() = Gradient{};
        }
        if (mode == kTwoGradients) {
            if (has_min) native_to_particle_gradient(ng_min, g.edit_min_gradient());
            else g.edit_min_gradient() = Gradient{};
        } else if (g.gradients) {
            g.gradients.ensure().min_gradient.reset();
        }
    } else {
        g.gradients.reset();
    }
}

}  // namespace

// --- ParticleSystem -------------------------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.ParticleSystem::get_isPlaying_Injected(System.IntPtr)", bool, ps_is_playing, (intptr_t self)) {
    ParticleSystem* ps = for_inspect(self);
    return ps && ((ps->playing && !ps->paused) || play_on_awake_pending(ps));
}

RADICAL_ICALL("UnityEngine.ParticleSystem::get_isEmitting_Injected(System.IntPtr)", bool, ps_is_emitting,
              (intptr_t self)) {
    ParticleSystem* ps = for_inspect(self);
    return ps && ((ps->playing && ps->emitting && !ps->paused) || play_on_awake_pending(ps));
}

RADICAL_ICALL("UnityEngine.ParticleSystem::get_isStopped_Injected(System.IntPtr)", bool, ps_is_stopped, (intptr_t self)) {
    ParticleSystem* ps = for_inspect(self);
    return !ps || (!ps->playing && !ps->paused && !play_on_awake_pending(ps));
}

RADICAL_ICALL("UnityEngine.ParticleSystem::get_isPaused_Injected(System.IntPtr)", bool, ps_is_paused, (intptr_t self)) {
    ParticleSystem* ps = for_inspect(self);
    return ps && ps->paused;
}

RADICAL_ICALL("UnityEngine.ParticleSystem::get_particleCount_Injected(System.IntPtr)", int32_t, ps_particle_count,
              (intptr_t self)) {
    ParticleSystem* ps = for_inspect(self);
    return ps ? ps->particle_count() : 0;
}

RADICAL_ICALL("UnityEngine.ParticleSystem::get_time_Injected(System.IntPtr)", float, ps_get_time, (intptr_t self)) {
    ParticleSystem* ps = for_inspect(self);
    return ps ? ps->time : 0.0f;
}

RADICAL_ICALL("UnityEngine.ParticleSystem::set_time_Injected(System.IntPtr,System.Single)", void, ps_set_time,
              (intptr_t self, float t)) {
    if (ParticleSystem* ps = for_write(self)) set_time(ps, t);
}

RADICAL_ICALL("UnityEngine.ParticleSystem::get_totalTime_Injected(System.IntPtr)", float, ps_get_total_time,
              (intptr_t self)) {
    ParticleSystem* ps = for_inspect(self);
    return ps ? ps->total_time : 0.0f;
}

RADICAL_ICALL("UnityEngine.ParticleSystem::get_randomSeed_Injected(System.IntPtr)", uint32_t, ps_get_seed,
              (intptr_t self)) {
    ParticleSystem* ps = sys(self);
    return ps ? ps->cfg().main.random_seed : 0u;
}

RADICAL_ICALL("UnityEngine.ParticleSystem::set_randomSeed_Injected(System.IntPtr,System.UInt32)", void, ps_set_seed,
              (intptr_t self, uint32_t v)) {
    if (ParticleSystem* ps = for_write(self)) {
        auto& main = ps->edit().main;
        main.random_seed = v;
        main.auto_random_seed = false;
        if (!ps->playing) ps->rng_seeded = false;
    }
}

RADICAL_ICALL("UnityEngine.ParticleSystem::get_useAutoRandomSeed_Injected(System.IntPtr)", bool, ps_get_auto_seed,
              (intptr_t self)) {
    ParticleSystem* ps = sys(self);
    return ps ? ps->cfg().main.auto_random_seed : true;
}

RADICAL_ICALL("UnityEngine.ParticleSystem::set_useAutoRandomSeed_Injected(System.IntPtr,System.Boolean)", void,
              ps_set_auto_seed, (intptr_t self, bool v)) {
    if (ParticleSystem* ps = for_write(self)) {
        ps->edit().main.auto_random_seed = v;
        if (!ps->playing) ps->rng_seeded = false;
    }
}

RADICAL_ICALL("UnityEngine.ParticleSystem::get_has3DParticleRotations_Injected(System.IntPtr)", bool, ps_has_3d_rot,
              (intptr_t self)) {
    ParticleSystem* ps = sys(self);
    if (!ps) return false;
    const SystemConfig& c = ps->cfg();
    return c.main.rotation3d ||
           (c.rotation && c.rotation.raw()->enabled && c.rotation.raw()->separate_axes) ||
           (c.rotation_by_speed && c.rotation_by_speed.raw()->enabled && c.rotation_by_speed.raw()->separate_axes);
}

RADICAL_ICALL("UnityEngine.ParticleSystem::get_hasNonUniformParticleSizes_Injected(System.IntPtr)", bool,
              ps_has_nonuniform_size, (intptr_t self)) {
    ParticleSystem* ps = sys(self);
    return ps && ps->cfg().main.size3d;
}

RADICAL_ICALL("UnityEngine.ParticleSystem::get_proceduralSimulationSupported_Injected(System.IntPtr)", bool,
              ps_procedural_supported, (intptr_t self)) {
    return false;
}

RADICAL_ICALL("UnityEngine.ParticleSystem::Play_Injected(System.IntPtr,System.Boolean)", void, ps_play,
              (intptr_t self, bool with_children)) {
    for (ParticleSystem* ps : hierarchy(sys(self), with_children)) {
        // A pending Play On Awake can start the system inside prepare_write.
        // The same Play call must not consume a second automatic seed.
        const bool was_playing = ps->playing;
        prepare_write(ps);
        if (was_playing || !ps->playing) play(ps);
    }
}

RADICAL_ICALL("UnityEngine.ParticleSystem::Stop_Injected(System.IntPtr,System.Boolean,UnityEngine.ParticleSystemStopBehavior)",
              void, ps_stop, (intptr_t self, bool with_children, int32_t behavior)) {
    for (ParticleSystem* ps : hierarchy(sys(self), with_children)) {
        prepare_write(ps, behavior != 0);
        stop(ps, behavior);
    }
}

RADICAL_ICALL("UnityEngine.ParticleSystem::Pause_Injected(System.IntPtr,System.Boolean)", void, ps_pause,
              (intptr_t self, bool with_children)) {
    for (ParticleSystem* ps : hierarchy(sys(self), with_children)) {
        prepare_write(ps);
        pause(ps);
    }
}

RADICAL_ICALL("UnityEngine.ParticleSystem::Clear_Injected(System.IntPtr,System.Boolean)", void, ps_clear,
              (intptr_t self, bool with_children)) {
    for (ParticleSystem* ps : hierarchy(prepare_write(sys(self), false), with_children)) clear(ps);
}

RADICAL_ICALL("UnityEngine.ParticleSystem::IsAlive_Injected(System.IntPtr,System.Boolean)", bool, ps_is_alive,
              (intptr_t self, bool with_children)) {
    ParticleSystem* root = sys(self);
    const bool alive = is_alive(root);
    if (alive || !with_children) return alive;
    for (const ParticleSystem* ps : hierarchy(root, true))
        if (ps != root && is_alive(ps)) return true;
    return false;
}

RADICAL_ICALL("UnityEngine.ParticleSystem::Simulate_Injected(System.IntPtr,System.Single,System.Boolean,System.Boolean,System.Boolean)",
              void, ps_simulate, (intptr_t self, float t, bool with_children, bool restart, bool fixed_time_step)) {
    for (ParticleSystem* ps : hierarchy(sys(self), with_children)) {
        prepare_write(ps, !restart);
        simulate(ps, t, restart, fixed_time_step);
    }
}

RADICAL_ICALL("UnityEngine.ParticleSystem::Emit_Internal_Injected(System.IntPtr,System.Int32)", void, ps_emit,
              (intptr_t self, int32_t count)) {
    // A nested activation can already be running OnEnable while the outer transition unwinds.
    ParticleSystem* ps = for_write(self);
    if (ps && (!ps->deactivation_depth || player::active_in_hierarchy(ps->game_object))) emit(ps, count);
}

RADICAL_ICALL("UnityEngine.ParticleSystem::Emit_Injected(System.IntPtr,UnityEngine.ParticleSystem/EmitParams&,System.Int32)",
              void, ps_emit_params, (intptr_t self, const ManagedEmitParams* ep, int32_t count)) {
    ParticleSystem* ps = for_write(self);
    if (!ps || !ep || count <= 0) return;
    if (ps->deactivation_depth && !player::active_in_hierarchy(ps->game_object)) return;
    EmitParams params{};
    params.particle = particle_from_managed(ep->particle);
    params.particle.start_lifetime = ep->particle.start_lifetime;
    params.position_set = ep->position_set != 0;
    params.velocity_set = ep->velocity_set != 0;
    // axisOfRotation and meshIndex flags are preserved for ABI completeness; Radical's Particle
    // uses Euler rotation and submesh 0 rather than per-particle axis-angle or mesh index.
    params.axis_of_rotation_set = ep->axis_of_rotation_set != 0;
    params.rotation_set = ep->rotation_set != 0;
    params.angular_velocity_set = ep->angular_velocity_set != 0;
    params.start_size_set = ep->start_size_set != 0;
    params.start_color_set = ep->start_color_set != 0;
    params.random_seed_set = ep->random_seed_set != 0;
    params.start_lifetime_set = ep->start_lifetime_set != 0;
    params.mesh_index_set = ep->mesh_index_set != 0;
    params.apply_shape_to_position = ep->apply_shape_to_position != 0;
    emit(ps, params, count);
}

RADICAL_ICALL("UnityEngine.ParticleSystem::EmitOld_Internal_Injected(System.IntPtr,UnityEngine.ParticleSystem/Particle&)",
              void, ps_emit_old, (intptr_t self, const ManagedParticle* mp)) {
    ParticleSystem* ps = for_write(self);
    if (!ps || !mp) return;
    if (ps->deactivation_depth && !player::active_in_hierarchy(ps->game_object)) return;
    emit_particle(ps, particle_from_managed(*mp));
}

RADICAL_ICALL("UnityEngine.ParticleSystem::GetParticleCurrentSize_Injected(System.IntPtr,UnityEngine.ParticleSystem/Particle&)",
              float, ps_get_particle_current_size, (intptr_t self, const ManagedParticle* mp)) {
    ParticleSystem* ps = sys(self);
    if (!ps || !mp) return 0.0f;
    return current_size(ps, particle_from_managed(*mp));
}

RADICAL_ICALL("UnityEngine.ParticleSystem::GetParticleCurrentSize3D_Injected(System.IntPtr,UnityEngine.ParticleSystem/Particle&,UnityEngine.Vector3&)",
              void, ps_get_particle_current_size_3d, (intptr_t self, const ManagedParticle* mp, Vector3* out)) {
    if (!out) return;
    ParticleSystem* ps = sys(self);
    *out = (ps && mp) ? current_size_3d(ps, particle_from_managed(*mp)) : Vector3{0, 0, 0};
}

RADICAL_ICALL("UnityEngine.ParticleSystem::GetParticleCurrentColor_Injected(System.IntPtr,UnityEngine.ParticleSystem/Particle&,UnityEngine.Color32&)",
              void, ps_get_particle_current_color, (intptr_t self, const ManagedParticle* mp, void* out)) {
    if (!out) return;
    ParticleSystem* ps = sys(self);
    const uint32_t col = (ps && mp) ? current_color(ps, particle_from_managed(*mp)) : 0u;
    std::memcpy(out, &col, sizeof(col));
}

RADICAL_ICALL("UnityEngine.ParticleSystem::GetParticles_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&,System.Int32,System.Int32)",
              int32_t, ps_get_particles, (intptr_t self, BlittableArrayWrapper* w, int32_t size, int32_t offset)) {
    ParticleSystem* ps = for_inspect(self);
    if (!ps || !w || !w->data || w->size <= 0) return 0;
    const int32_t live = ps->particle_count();
    offset = std::clamp(offset, 0, live);
    int32_t n = size < 0 ? w->size : std::min(size, w->size);
    n = std::min(n, live - offset);
    auto* out = static_cast<ManagedParticle*>(w->data);
    for (int32_t i = 0; i < n; i++) particle_to_managed(ps->particles[size_t(offset + i)], out[i]);
    return std::max(0, n);
}

RADICAL_ICALL("UnityEngine.ParticleSystem::SetParticles_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&,System.Int32,System.Int32)",
              void, ps_set_particles, (intptr_t self, BlittableArrayWrapper* w, int32_t size, int32_t offset)) {
    ParticleSystem* ps = for_write(self);
    if (!ps || !w) return;
    const int32_t avail = w->data ? w->size : 0;
    int32_t n = size < 0 ? avail : std::min(size, avail);
    const int32_t max = ps->cfg().main.max_particles;
    offset = std::clamp(offset, 0, ps->particle_count());
    n = std::clamp(n, 0, std::max(0, max - offset));
    // Unity keeps the particles before `offset` and replaces the rest with the array's.
    ps->particles.resize(size_t(offset));
    if (ps->physics_state) {
        for (auto& list : ps->physics_state->trigger_events) {
            for (TriggerParticleEntry& e : list) {
                if (e.live_index >= uint32_t(offset)) e.live_index = ParticlePhysicsState::kInvalidTriggerLiveIndex;
            }
        }
    }
    if (ps->particles.capacity() < size_t(offset + n)) ps->particles.reserve(size_t(offset + n));
    const auto* in = static_cast<const ManagedParticle*>(w->data);
    for (int32_t i = 0; i < n; i++) {
        const ManagedParticle& m = in[i];
        // Unity drops particles with remainingLifetime <= 0 immediately in SetParticles.
        if (!(m.lifetime > 0.0f)) continue;
        ps->particles.push_back(particle_from_managed(m));
    }
    particles::sync_nonempty(ps);
}

// Unity 2020 passes the managed ParticleSystem as the implicit receiver. Forward its cached pointer
// so reads, writes and child traversal follow the same rules as the injected calls.
RADICAL_DIRECT_GET("UnityEngine.ParticleSystem::get_isPlaying()", bool, ps_is_playing_direct, ps_is_playing)
RADICAL_DIRECT_GET("UnityEngine.ParticleSystem::get_isEmitting()", bool, ps_is_emitting_direct, ps_is_emitting)
RADICAL_DIRECT_GET("UnityEngine.ParticleSystem::get_isStopped()", bool, ps_is_stopped_direct, ps_is_stopped)
RADICAL_DIRECT_GET("UnityEngine.ParticleSystem::get_isPaused()", bool, ps_is_paused_direct, ps_is_paused)
RADICAL_DIRECT_GET("UnityEngine.ParticleSystem::get_particleCount()", int32_t, ps_particle_count_direct,
                   ps_particle_count)
RADICAL_DIRECT_PROP("UnityEngine.ParticleSystem", time, float, "System.Single", ps_get_time, ps_set_time)
RADICAL_DIRECT_PROP("UnityEngine.ParticleSystem", randomSeed, uint32_t, "System.UInt32", ps_get_seed, ps_set_seed)
RADICAL_DIRECT_PROP("UnityEngine.ParticleSystem", useAutoRandomSeed, bool, "System.Boolean", ps_get_auto_seed,
                    ps_set_auto_seed)
RADICAL_DIRECT_VOID4("UnityEngine.ParticleSystem::Simulate(System.Single,System.Boolean,System.Boolean,System.Boolean)",
                     ps_simulate_direct, ps_simulate, float, bool, bool, bool)

// Unity 2020 passes Particle[] directly. Its 132-byte elements match ManagedParticle.
// Use the actual array capacity even when the caller requests all live particles.
static BlittableArrayWrapper particle_array(Il2CppArray* array) {
    if (!array) return {};
    return {managed::array_data(array), int32_t(il2cpp::il2cpp_array_length(array)), 0};
}

RADICAL_ICALL("UnityEngine.ParticleSystem::GetParticles(UnityEngine.ParticleSystem/Particle[],System.Int32,System.Int32)",
              int32_t, ps_get_particles_direct, (Il2CppObject* self, Il2CppArray* array, int32_t size, int32_t offset)) {
    auto view = particle_array(array);
    return ps_get_particles(managed::cached_ptr(self), &view, size, offset);
}

RADICAL_ICALL("UnityEngine.ParticleSystem::SetParticles(UnityEngine.ParticleSystem/Particle[],System.Int32,System.Int32)",
              void, ps_set_particles_direct, (Il2CppObject* self, Il2CppArray* array, int32_t size, int32_t offset)) {
    auto view = particle_array(array);
    ps_set_particles(managed::cached_ptr(self), &view, size, offset);
}

RADICAL_DIRECT_VOID1("UnityEngine.ParticleSystem::Play(System.Boolean)", ps_play_direct, ps_play, bool)
RADICAL_DIRECT_VOID2("UnityEngine.ParticleSystem::Stop(System.Boolean,UnityEngine.ParticleSystemStopBehavior)",
                     ps_stop_direct, ps_stop, bool, int32_t)
RADICAL_DIRECT_VOID1("UnityEngine.ParticleSystem::Pause(System.Boolean)", ps_pause_direct, ps_pause, bool)
RADICAL_DIRECT_VOID1("UnityEngine.ParticleSystem::Clear(System.Boolean)", ps_clear_direct, ps_clear, bool)
RADICAL_DIRECT_CALL1("UnityEngine.ParticleSystem::IsAlive(System.Boolean)", bool, ps_is_alive_direct, ps_is_alive, bool)
RADICAL_DIRECT_GET("UnityEngine.ParticleSystem::get_proceduralSimulationSupported()", bool,
                   ps_procedural_supported_direct, ps_procedural_supported)
RADICAL_DIRECT_VOID1("UnityEngine.ParticleSystem::Emit_Internal(System.Int32)", ps_emit_direct, ps_emit, int32_t)

// --- MainModule -----------------------------------------------------------------------------------------------------

#define PS_MAIN_GET(prop, type, expr, def)                                                                        \
    RADICAL_ICALL("UnityEngine.ParticleSystem/MainModule::get_" #prop "()", type, main_get_##prop,               \
                  (ModuleRef * m)) {                                                                              \
        ParticleSystem* ps = sys(m);                                                                              \
        if (!ps) return def;                                                                                      \
        const MainModule& v = ps->cfg().main;                                                                     \
        return expr;                                                                                              \
    }
#define PS_MAIN_SET(prop, arg, type, stmt)                                                                         \
    RADICAL_ICALL("UnityEngine.ParticleSystem/MainModule::set_" #prop "(" arg ")", void, main_set_##prop,          \
                  (ModuleRef * m, type x)) {                                                                       \
        if (ParticleSystem* ps = for_write(m)) {                                                                   \
            MainModule& v = ps->edit().main;                                                                       \
            stmt;                                                                                                  \
        }                                                                                                          \
    }

PS_MAIN_GET(duration, float, v.duration, 0.0f)
PS_MAIN_SET(duration, "System.Single", float, v.duration = std::max(0.05f, x))
PS_MAIN_GET(loop, bool, v.looping, false)
PS_MAIN_SET(loop, "System.Boolean", bool, v.looping = x)
PS_MAIN_GET(prewarm, bool, v.prewarm, false)
PS_MAIN_SET(prewarm, "System.Boolean", bool, v.prewarm = x)
PS_MAIN_GET(startDelayMultiplier, float, multiplier(v.start_delay), 0.0f)
PS_MAIN_SET(startDelayMultiplier, "System.Single", float, set_multiplier(v.start_delay, x))
PS_MAIN_GET(startLifetimeMultiplier, float, multiplier(v.start_lifetime), 0.0f)
PS_MAIN_SET(startLifetimeMultiplier, "System.Single", float, set_multiplier(v.start_lifetime, x))
PS_MAIN_GET(startSpeedMultiplier, float, multiplier(v.start_speed), 0.0f)
PS_MAIN_SET(startSpeedMultiplier, "System.Single", float, set_multiplier(v.start_speed, x))
PS_MAIN_GET(startSize3D, bool, v.size3d, false)
PS_MAIN_SET(startSize3D, "System.Boolean", bool, v.size3d = x)
PS_MAIN_GET(startSizeMultiplier, float, multiplier(v.start_size), 0.0f)
PS_MAIN_SET(startSizeMultiplier, "System.Single", float, set_multiplier(v.start_size, x))
PS_MAIN_GET(startSizeXMultiplier, float, multiplier(v.start_size), 0.0f)
PS_MAIN_SET(startSizeXMultiplier, "System.Single", float, set_multiplier(v.start_size, x))
PS_MAIN_GET(startSizeYMultiplier, float, multiplier(v.start_size_y), 0.0f)
PS_MAIN_SET(startSizeYMultiplier, "System.Single", float, set_multiplier(v.start_size_y, x))
PS_MAIN_GET(startSizeZMultiplier, float, multiplier(v.start_size_z), 0.0f)
PS_MAIN_SET(startSizeZMultiplier, "System.Single", float, set_multiplier(v.start_size_z, x))
PS_MAIN_GET(startRotation3D, bool, v.rotation3d, false)
PS_MAIN_SET(startRotation3D, "System.Boolean", bool, v.rotation3d = x)
PS_MAIN_GET(startRotationMultiplier, float, multiplier(v.start_rotation), 0.0f)
PS_MAIN_SET(startRotationMultiplier, "System.Single", float, set_multiplier(v.start_rotation, x))
PS_MAIN_GET(startRotationXMultiplier, float, multiplier(v.start_rotation_x), 0.0f)
PS_MAIN_SET(startRotationXMultiplier, "System.Single", float, set_multiplier(v.start_rotation_x, x))
PS_MAIN_GET(startRotationYMultiplier, float, multiplier(v.start_rotation_y), 0.0f)
PS_MAIN_SET(startRotationYMultiplier, "System.Single", float, set_multiplier(v.start_rotation_y, x))
PS_MAIN_GET(startRotationZMultiplier, float, multiplier(v.start_rotation), 0.0f)
PS_MAIN_SET(startRotationZMultiplier, "System.Single", float, set_multiplier(v.start_rotation, x))
PS_MAIN_GET(flipRotation, float, v.flip_rotation, 0.0f)
PS_MAIN_SET(flipRotation, "System.Single", float, v.flip_rotation = x)
PS_MAIN_GET(gravityModifierMultiplier, float, multiplier(v.gravity_modifier), 0.0f)
PS_MAIN_SET(gravityModifierMultiplier, "System.Single", float, set_multiplier(v.gravity_modifier, x))
PS_MAIN_GET(simulationSpace, int32_t, v.simulation_space, 0)
PS_MAIN_SET(simulationSpace, "UnityEngine.ParticleSystemSimulationSpace", int32_t, v.simulation_space = x)
PS_MAIN_GET(simulationSpeed, float, v.simulation_speed, 1.0f)
PS_MAIN_SET(simulationSpeed, "System.Single", float, v.simulation_speed = x)
PS_MAIN_GET(useUnscaledTime, bool, v.use_unscaled_time, false)
PS_MAIN_SET(useUnscaledTime, "System.Boolean", bool, v.use_unscaled_time = x)
PS_MAIN_GET(scalingMode, int32_t, v.scaling_mode, 1)
PS_MAIN_SET(scalingMode, "UnityEngine.ParticleSystemScalingMode", int32_t, v.scaling_mode = x)
PS_MAIN_GET(playOnAwake, bool, v.play_on_awake, false)
PS_MAIN_SET(playOnAwake, "System.Boolean", bool, v.play_on_awake = x)
PS_MAIN_GET(maxParticles, int32_t, v.max_particles, 0)
PS_MAIN_SET(maxParticles, "System.Int32", int32_t, v.max_particles = std::max(0, x))
PS_MAIN_GET(emitterVelocityMode, int32_t, v.emitter_velocity_mode, 1)
PS_MAIN_SET(emitterVelocityMode, "UnityEngine.ParticleSystemEmitterVelocityMode", int32_t, v.emitter_velocity_mode = x)
PS_MAIN_GET(stopAction, int32_t, v.stop_action, 0)
PS_MAIN_SET(stopAction, "UnityEngine.ParticleSystemStopAction", int32_t, v.stop_action = x)
PS_MAIN_GET(cullingMode, int32_t, v.culling_mode, 0)
PS_MAIN_SET(cullingMode, "UnityEngine.ParticleSystemCullingMode", int32_t, v.culling_mode = x)

#undef PS_MAIN_GET
#undef PS_MAIN_SET

RADICAL_ICALL("UnityEngine.ParticleSystem/MainModule::get_customSimulationSpace_Injected(UnityEngine.ParticleSystem/MainModule&)",
              intptr_t, main_get_custom_space, (ModuleRef * m)) {
    static const bool direct = module_getter_returns_wrapper("MainModule", "get_customSimulationSpace_Injected", 1);
    ParticleSystem* ps = sys(m);
    return ps ? return_module_object(find_object(ps->cfg().main.custom_space_id), direct) : 0;
}
RADICAL_ICALL("UnityEngine.ParticleSystem/MainModule::set_customSimulationSpace_Injected(UnityEngine.ParticleSystem/MainModule&,System.IntPtr)",
              void, main_set_custom_space, (ModuleRef * m, intptr_t t)) {
    if (ParticleSystem* ps = for_write(m)) {
        Object* o = object_from_ptr(t);
        const bool ok = o && !o->is_destroyed() &&
                        (o->class_id == ClassID::Transform || o->class_id == ClassID::RectTransform);
        ps->edit().main.custom_space_id = ok ? o->instance_id : 0;
    }
}
RADICAL_ICALL("UnityEngine.ParticleSystem/MainModule::get_emitterVelocity_Injected(UnityEngine.ParticleSystem/MainModule&,UnityEngine.Vector3&)",
              void, main_get_emitter_velocity, (ModuleRef * m, Vector3* out)) {
    if (!out) return;
    ParticleSystem* ps = sys(m);
    *out = ps ? ps->cfg().main.custom_emitter_velocity : Vector3{0, 0, 0};
}
RADICAL_ICALL("UnityEngine.ParticleSystem/MainModule::set_emitterVelocity_Injected(UnityEngine.ParticleSystem/MainModule&,UnityEngine.Vector3&)",
              void, main_set_emitter_velocity, (ModuleRef * m, Vector3* in)) {
    if (ParticleSystem* ps = for_write(m); ps && in) ps->edit().main.custom_emitter_velocity = *in;
}

// Unity 2020's static injected accessors take an explicit ref MainModule. Its single managed
// ParticleSystem field has the same layout as the implicit module receiver above.
RADICAL_ICALL("UnityEngine.ParticleSystem/MainModule::get_playOnAwake_Injected(UnityEngine.ParticleSystem/MainModule&)",
              bool, main_get_play_on_awake_injected, (ModuleRef* m)) {
    return main_get_playOnAwake(m);
}

RADICAL_ICALL("UnityEngine.ParticleSystem/MainModule::set_playOnAwake_Injected(UnityEngine.ParticleSystem/MainModule&,System.Boolean)",
              void, main_set_play_on_awake_injected, (ModuleRef* m, bool value)) {
    main_set_playOnAwake(m, value);
}

RADICAL_ICALL("UnityEngine.ParticleSystem/MainModule::get_simulationSpace_Injected(UnityEngine.ParticleSystem/MainModule&)",
              int32_t, main_get_simulation_space_injected, (ModuleRef* m)) {
    return main_get_simulationSpace(m);
}

RADICAL_ICALL("UnityEngine.ParticleSystem/MainModule::set_simulationSpace_Injected(UnityEngine.ParticleSystem/MainModule&,UnityEngine.ParticleSystemSimulationSpace)",
              void, main_set_simulation_space_injected, (ModuleRef* m, int32_t value)) {
    main_set_simulationSpace(m, value);
}

RADICAL_ICALL("UnityEngine.ParticleSystem/MainModule::get_maxParticles_Injected(UnityEngine.ParticleSystem/MainModule&)",
              int32_t, main_get_max_particles_injected, (ModuleRef* m)) {
    return main_get_maxParticles(m);
}

RADICAL_ICALL("UnityEngine.ParticleSystem/MainModule::set_maxParticles_Injected(UnityEngine.ParticleSystem/MainModule&,System.Int32)",
              void, main_set_max_particles_injected, (ModuleRef* m, int32_t value)) {
    main_set_maxParticles(m, value);
}

RADICAL_ICALL("UnityEngine.ParticleSystem/MainModule::set_prewarm_Injected(UnityEngine.ParticleSystem/MainModule&,System.Boolean)",
              void, main_set_prewarm_injected, (ModuleRef* m, bool value)) {
    main_set_prewarm(m, value);
}

RADICAL_ICALL("UnityEngine.ParticleSystem/MainModule::get_cullingMode_Injected(UnityEngine.ParticleSystem/MainModule&)",
              int32_t, main_get_culling_mode_injected, (ModuleRef* m)) {
    return main_get_cullingMode(m);
}

RADICAL_ICALL("UnityEngine.ParticleSystem/MainModule::set_cullingMode_Injected(UnityEngine.ParticleSystem/MainModule&,UnityEngine.ParticleSystemCullingMode)",
              void, main_set_culling_mode_injected, (ModuleRef* m, int32_t value)) {
    main_set_cullingMode(m, value);
}

#define PS_MAIN_CURVE_2020(prop, field, slot_base)                                                                  \
    RADICAL_ICALL("UnityEngine.ParticleSystem/MainModule::get_" #prop                                              \
                  "_Injected(UnityEngine.ParticleSystem/MainModule&,UnityEngine.ParticleSystem/MinMaxCurve&)",      \
                  void, main_get_##prop##_2020, (ModuleRef * m, ManagedMinMaxCurve * out)) {                       \
        if (!out) return;                                                                                           \
        if (ParticleSystem* ps = sys(m)) to_managed_curve(ps->cfg().main.field, out);                               \
        else std::memset(out, 0, sizeof *out);                                                                      \
    }                                                                                                               \
    RADICAL_ICALL("UnityEngine.ParticleSystem/MainModule::set_" #prop                                              \
                  "_Injected(UnityEngine.ParticleSystem/MainModule&,UnityEngine.ParticleSystem/MinMaxCurve&)",      \
                  void, main_set_##prop##_2020, (ModuleRef * m, ManagedMinMaxCurve * in)) {                        \
        if (ParticleSystem* ps = for_write(m)) from_managed_curve(ps, slot_base, in, ps->edit().main.field);        \
    }

PS_MAIN_CURVE_2020(startLifetime, start_lifetime, kSlotStartLifetime)
PS_MAIN_CURVE_2020(startSpeed, start_speed, kSlotStartSpeed)
PS_MAIN_CURVE_2020(startSize, start_size, kSlotStartSize)

#undef PS_MAIN_CURVE_2020

RADICAL_ICALL("UnityEngine.ParticleSystem/MainModule::get_startColor_Injected(UnityEngine.ParticleSystem/MainModule&,UnityEngine.ParticleSystem/MinMaxGradient&)",
              void, main_get_start_color_2020, (ModuleRef* m, ManagedMinMaxGradient* out)) {
    if (!out) return;
    if (ParticleSystem* ps = sys(m)) to_managed_gradient(ps->cfg().main.start_color, out);
    else std::memset(out, 0, sizeof *out);
}

RADICAL_ICALL("UnityEngine.ParticleSystem/MainModule::set_startColor_Injected(UnityEngine.ParticleSystem/MainModule&,UnityEngine.ParticleSystem/MinMaxGradient&)",
              void, main_set_start_color_2020, (ModuleRef* m, ManagedMinMaxGradient* in)) {
    if (ParticleSystem* ps = for_write(m)) from_managed_gradient(in, ps->edit().main.start_color);
}

#define PS_MAIN_CURVE(prop, field, slot_base)                                                                       \
    RADICAL_ICALL("UnityEngine.ParticleSystem/MainModule::get_" #prop                                              \
                  "Blittable_Injected(UnityEngine.ParticleSystem/MainModule&,UnityEngine.ParticleSystem/"         \
                  "MinMaxCurveBlittable&)",                                                                         \
                  void, main_get_##prop, (ModuleRef * m, MinMaxCurveBlittable * out)) {                            \
        if (!out) return;                                                                                           \
        std::memset(out, 0, sizeof *out);                                                                           \
        if (ParticleSystem* ps = sys(m)) to_blittable(*ps, slot_base, ps->cfg().main.field, out);                   \
    }                                                                                                               \
    RADICAL_ICALL("UnityEngine.ParticleSystem/MainModule::set_" #prop                                              \
                  "Blittable_Injected(UnityEngine.ParticleSystem/MainModule&,UnityEngine.ParticleSystem/"         \
                  "MinMaxCurveBlittable&)",                                                                         \
                  void, main_set_##prop, (ModuleRef * m, MinMaxCurveBlittable * in)) {                             \
        if (ParticleSystem* ps = for_write(m)) from_blittable(ps, slot_base, in, ps->edit().main.field);            \
    }

PS_MAIN_CURVE(startDelay, start_delay, kSlotStartDelay)
PS_MAIN_CURVE(startLifetime, start_lifetime, kSlotStartLifetime)
PS_MAIN_CURVE(startSpeed, start_speed, kSlotStartSpeed)
PS_MAIN_CURVE(startSize, start_size, kSlotStartSize)
PS_MAIN_CURVE(startSizeX, start_size, kSlotStartSize)
PS_MAIN_CURVE(startSizeY, start_size_y, kSlotStartSizeY)
PS_MAIN_CURVE(startSizeZ, start_size_z, kSlotStartSizeZ)
PS_MAIN_CURVE(startRotation, start_rotation, kSlotStartRotation)
PS_MAIN_CURVE(startRotationX, start_rotation_x, kSlotStartRotationX)
PS_MAIN_CURVE(startRotationY, start_rotation_y, kSlotStartRotationY)
PS_MAIN_CURVE(startRotationZ, start_rotation, kSlotStartRotation)
PS_MAIN_CURVE(gravityModifier, gravity_modifier, kSlotGravityModifier)

#undef PS_MAIN_CURVE

RADICAL_ICALL("UnityEngine.ParticleSystem/MainModule::get_startColorBlittable_Injected(UnityEngine.ParticleSystem/MainModule&,UnityEngine.ParticleSystem/MinMaxGradientBlittable&)",
              void, main_get_start_color, (ModuleRef * m, MinMaxGradientBlittable* out)) {
    if (!out) return;
    std::memset(out, 0, sizeof *out);
    if (ParticleSystem* ps = sys(m))
        to_blittable_gradient(*ps, kGradSlotStartColor, ps->cfg().main.start_color, out);
}

RADICAL_ICALL("UnityEngine.ParticleSystem/MainModule::set_startColorBlittable_Injected(UnityEngine.ParticleSystem/MainModule&,UnityEngine.ParticleSystem/MinMaxGradientBlittable&)",
              void, main_set_start_color, (ModuleRef * m, MinMaxGradientBlittable* in)) {
    if (ParticleSystem* ps = for_write(m))
        from_blittable_gradient(ps, kGradSlotStartColor, in, ps->edit().main.start_color);
}

// --- EmissionModule -------------------------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.ParticleSystem/EmissionModule::get_enabled()", bool, emission_get_enabled, (ModuleRef * m)) {
    ParticleSystem* ps = sys(m);
    return ps && ps->cfg().emission.enabled;
}
RADICAL_ICALL("UnityEngine.ParticleSystem/EmissionModule::set_enabled(System.Boolean)", void, emission_set_enabled,
              (ModuleRef * m, bool v)) {
    if (ParticleSystem* ps = for_write(m)) ps->edit().emission.enabled = v;
}
RADICAL_ICALL("UnityEngine.ParticleSystem/EmissionModule::get_rateOverTimeMultiplier()", float, emission_get_rate_mul,
              (ModuleRef * m)) {
    ParticleSystem* ps = sys(m);
    return ps ? multiplier(ps->cfg().emission.rate_over_time) : 0.0f;
}
RADICAL_ICALL("UnityEngine.ParticleSystem/EmissionModule::set_rateOverTimeMultiplier(System.Single)", void,
              emission_set_rate_mul, (ModuleRef * m, float v)) {
    if (ParticleSystem* ps = for_write(m)) set_multiplier(ps->edit().emission.rate_over_time, v);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/EmissionModule::get_rateOverDistanceMultiplier()", float,
              emission_get_dist_mul, (ModuleRef * m)) {
    ParticleSystem* ps = sys(m);
    return ps ? multiplier(ps->cfg().emission.rate_over_distance) : 0.0f;
}
RADICAL_ICALL("UnityEngine.ParticleSystem/EmissionModule::set_rateOverDistanceMultiplier(System.Single)", void,
              emission_set_dist_mul, (ModuleRef * m, float v)) {
    if (ParticleSystem* ps = for_write(m)) set_multiplier(ps->edit().emission.rate_over_distance, v);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/EmissionModule::set_enabled_Injected(UnityEngine.ParticleSystem/EmissionModule&,System.Boolean)",
              void, emission_set_enabled_injected, (ModuleRef* m, bool v)) {
    emission_set_enabled(m, v);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/EmissionModule::set_rateOverTimeMultiplier_Injected(UnityEngine.ParticleSystem/EmissionModule&,System.Single)",
              void, emission_set_rate_mul_injected, (ModuleRef* m, float v)) {
    emission_set_rate_mul(m, v);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/EmissionModule::set_rateOverDistanceMultiplier_Injected(UnityEngine.ParticleSystem/EmissionModule&,System.Single)",
              void, emission_set_dist_mul_injected, (ModuleRef* m, float v)) {
    emission_set_dist_mul(m, v);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/EmissionModule::get_rateOverTime_Injected(UnityEngine.ParticleSystem/EmissionModule&,UnityEngine.ParticleSystem/MinMaxCurve&)",
              void, emission_get_rate_2020, (ModuleRef* m, ManagedMinMaxCurve* out)) {
    if (!out) return;
    if (ParticleSystem* ps = sys(m)) to_managed_curve(ps->cfg().emission.rate_over_time, out);
    else std::memset(out, 0, sizeof *out);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/EmissionModule::set_rateOverTime_Injected(UnityEngine.ParticleSystem/EmissionModule&,UnityEngine.ParticleSystem/MinMaxCurve&)",
              void, emission_set_rate_2020, (ModuleRef* m, ManagedMinMaxCurve* in)) {
    if (ParticleSystem* ps = for_write(m))
        from_managed_curve(ps, kSlotRateOverTime, in, ps->edit().emission.rate_over_time);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/EmissionModule::get_rateOverTimeBlittable_Injected(UnityEngine.ParticleSystem/EmissionModule&,UnityEngine.ParticleSystem/MinMaxCurveBlittable&)",
              void, emission_get_rate, (ModuleRef * m, MinMaxCurveBlittable* out)) {
    if (!out) return;
    std::memset(out, 0, sizeof *out);
    if (ParticleSystem* ps = sys(m)) to_blittable(*ps, kSlotRateOverTime, ps->cfg().emission.rate_over_time, out);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/EmissionModule::set_rateOverTimeBlittable_Injected(UnityEngine.ParticleSystem/EmissionModule&,UnityEngine.ParticleSystem/MinMaxCurveBlittable&)",
              void, emission_set_rate, (ModuleRef * m, MinMaxCurveBlittable* in)) {
    if (ParticleSystem* ps = for_write(m))
        from_blittable(ps, kSlotRateOverTime, in, ps->edit().emission.rate_over_time);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/EmissionModule::get_rateOverDistanceBlittable_Injected(UnityEngine.ParticleSystem/EmissionModule&,UnityEngine.ParticleSystem/MinMaxCurveBlittable&)",
              void, emission_get_dist, (ModuleRef * m, MinMaxCurveBlittable* out)) {
    if (!out) return;
    std::memset(out, 0, sizeof *out);
    if (ParticleSystem* ps = sys(m))
        to_blittable(*ps, kSlotRateOverDistance, ps->cfg().emission.rate_over_distance, out);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/EmissionModule::set_rateOverDistanceBlittable_Injected(UnityEngine.ParticleSystem/EmissionModule&,UnityEngine.ParticleSystem/MinMaxCurveBlittable&)",
              void, emission_set_dist, (ModuleRef * m, MinMaxCurveBlittable* in)) {
    if (ParticleSystem* ps = for_write(m))
        from_blittable(ps, kSlotRateOverDistance, in, ps->edit().emission.rate_over_distance);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/EmissionModule::get_burstCount()", int32_t, emission_get_burst_count,
              (ModuleRef * m)) {
    ParticleSystem* ps = sys(m);
    return ps ? int32_t(ps->cfg().emission.bursts.size()) : 0;
}
RADICAL_ICALL("UnityEngine.ParticleSystem/EmissionModule::set_burstCount(System.Int32)", void, emission_set_burst_count,
              (ModuleRef * m, int32_t n)) {
    if (ParticleSystem* ps = for_write(m)) {
        const size_t clamped = size_t(std::clamp(n, 0, 64));
        ps->edit().emission.bursts.resize(clamped);
        ps->release_cached_curve_handles_from(kSlotBurstBase + uint32_t(clamped) * 2u);
    }
}
RADICAL_ICALL("UnityEngine.ParticleSystem/EmissionModule::GetBurst_Injected(UnityEngine.ParticleSystem/EmissionModule&,System.Int32,UnityEngine.ParticleSystem/Burst&)",
              void, emission_get_burst, (ModuleRef * m, int32_t i, ManagedBurst* out)) {
    if (!out) return;
    std::memset(out, 0, sizeof *out);
    ParticleSystem* ps = sys(m);
    if (!ps || i < 0 || size_t(i) >= ps->cfg().emission.bursts.size()) return;
    const Burst& b = ps->cfg().emission.bursts[size_t(i)];
    out->time = b.time;
    to_blittable(*ps, kSlotBurstBase + uint32_t(i) * 2u, b.count, &out->count);
    // UnityEngine.ParticleSystem.Burst stores m_RepeatCount = cycleCount - 1 (-1: infinite, 0: 1 cycle).
    out->repeat_count = b.cycles <= 0 ? -1 : (b.cycles - 1);
    out->repeat_interval = b.interval;
    out->inv_probability = 1 - b.probability;
}
RADICAL_ICALL("UnityEngine.ParticleSystem/EmissionModule::SetBurst_Injected(UnityEngine.ParticleSystem/EmissionModule&,System.Int32,UnityEngine.ParticleSystem/Burst&)",
              void, emission_set_burst, (ModuleRef * m, int32_t i, ManagedBurst* in)) {
    ParticleSystem* ps = for_write(m);
    if (!ps || !in || i < 0 || size_t(i) >= ps->cfg().emission.bursts.size()) return;
    Burst& b = ps->edit().emission.bursts[size_t(i)];
    b.time = in->time;
    from_blittable(ps, kSlotBurstBase + uint32_t(i) * 2u, &in->count, b.count);
    b.cycles = in->repeat_count < 0 ? 0 : (in->repeat_count == INT32_MAX ? INT32_MAX : (in->repeat_count + 1));
    b.interval = std::max(in->repeat_interval, 1e-4f);
    b.probability = 1 - in->inv_probability;
}

// --- ShapeModule ----------------------------------------------------------------------------------------------------

#define PS_MODULE_PROP(module, member, prop, getter_type, arg, expr_get, stmt_set, def)                            \
    RADICAL_ICALL("UnityEngine.ParticleSystem/" #module "::get_" #prop "()", getter_type,                         \
                  module##_get_##prop, (ModuleRef * m)) {                                                         \
        ParticleSystem* ps = sys(m);                                                                              \
        if (!ps) return def;                                                                                      \
        const auto& v = ps->cfg().member;                                                                         \
        return expr_get;                                                                                          \
    }                                                                                                             \
    RADICAL_ICALL("UnityEngine.ParticleSystem/" #module "::set_" #prop "(" arg ")", void, module##_set_##prop,    \
                  (ModuleRef * m, getter_type x)) {                                                               \
        if (ParticleSystem* ps = for_write(m)) {                                                                  \
            auto& v = ps->edit().member;                                                                          \
            stmt_set;                                                                                             \
        }                                                                                                         \
    }

PS_MODULE_PROP(ShapeModule, shape, enabled, bool, "System.Boolean", v.enabled, v.enabled = x, false)
PS_MODULE_PROP(ShapeModule, shape, shapeType, int32_t, "UnityEngine.ParticleSystemShapeType", v.type, v.type = x, 0)
PS_MODULE_PROP(ShapeModule, shape, alignToDirection, bool, "System.Boolean", v.align_to_direction,
               v.align_to_direction = x, false)
PS_MODULE_PROP(ShapeModule, shape, radius, float, "System.Single", v.radius.value, v.radius.value = x, 0.0f)
PS_MODULE_PROP(ShapeModule, shape, radiusThickness, float, "System.Single", v.radius_thickness,
               v.radius_thickness = x, 0.0f)
PS_MODULE_PROP(ShapeModule, shape, angle, float, "System.Single", v.angle, v.angle = x, 0.0f)
PS_MODULE_PROP(ShapeModule, shape, length, float, "System.Single", v.length, v.length = x, 0.0f)
PS_MODULE_PROP(ShapeModule, shape, arc, float, "System.Single", v.arc.value, v.arc.value = x, 0.0f)
PS_MODULE_PROP(ShapeModule, shape, randomDirectionAmount, float, "System.Single", v.random_direction,
               v.random_direction = x, 0.0f)
PS_MODULE_PROP(ShapeModule, shape, sphericalDirectionAmount, float, "System.Single", v.spherical_direction,
               v.spherical_direction = x, 0.0f)
PS_MODULE_PROP(ShapeModule, shape, randomPositionAmount, float, "System.Single", v.random_position,
               v.random_position = x, 0.0f)
PS_MODULE_PROP(ShapeModule, shape, radiusMode, int32_t, "UnityEngine.ParticleSystemShapeMultiModeValue",
               v.radius.mode, v.radius.mode = x, 0)
PS_MODULE_PROP(ShapeModule, shape, radiusSpread, float, "System.Single", v.radius.spread, v.radius.spread = x, 0.0f)
PS_MODULE_PROP(ShapeModule, shape, arcMode, int32_t, "UnityEngine.ParticleSystemShapeMultiModeValue", v.arc.mode,
               v.arc.mode = x, 0)
PS_MODULE_PROP(ShapeModule, shape, arcSpread, float, "System.Single", v.arc.spread, v.arc.spread = x, 0.0f)
PS_MODULE_PROP(ShapeModule, shape, meshShapeType, int32_t, "UnityEngine.ParticleSystemMeshShapeType",
               v.mesh_shape_type, v.mesh_shape_type = x, 0)
PS_MODULE_PROP(ShapeModule, shape, normalOffset, float, "System.Single", v.mesh_normal_offset,
               v.mesh_normal_offset = x, 0.0f)
PS_MODULE_PROP(ShapeModule, shape, useMeshMaterialIndex, bool, "System.Boolean", v.use_mesh_material_index,
               v.use_mesh_material_index = x, false)
PS_MODULE_PROP(ShapeModule, shape, meshMaterialIndex, int32_t, "System.Int32", v.mesh_material_index,
               v.mesh_material_index = x, 0)
PS_MODULE_PROP(ShapeModule, shape, useMeshColors, bool, "System.Boolean", v.use_mesh_colors, v.use_mesh_colors = x,
               true)

// Unity 2020 static injected ShapeModule getters/setters.
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::get_shapeType_Injected(UnityEngine.ParticleSystem/ShapeModule&)",
              int32_t, shape_get_shape_type_injected, (ModuleRef* m)) {
    return ShapeModule_get_shapeType(m);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_shapeType_Injected(UnityEngine.ParticleSystem/ShapeModule&,UnityEngine.ParticleSystemShapeType)",
              void, shape_set_shape_type_injected, (ModuleRef* m, int32_t v)) {
    ShapeModule_set_shapeType(m, v);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::get_meshShapeType_Injected(UnityEngine.ParticleSystem/ShapeModule&)",
              int32_t, shape_get_mesh_shape_type_injected, (ModuleRef* m)) {
    return ShapeModule_get_meshShapeType(m);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_meshShapeType_Injected(UnityEngine.ParticleSystem/ShapeModule&,UnityEngine.ParticleSystemMeshShapeType)",
              void, shape_set_mesh_shape_type_injected, (ModuleRef* m, int32_t v)) {
    ShapeModule_set_meshShapeType(m, v);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::get_normalOffset_Injected(UnityEngine.ParticleSystem/ShapeModule&)",
              float, shape_get_normal_offset_injected, (ModuleRef* m)) {
    return ShapeModule_get_normalOffset(m);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_normalOffset_Injected(UnityEngine.ParticleSystem/ShapeModule&,System.Single)",
              void, shape_set_normal_offset_injected, (ModuleRef* m, float v)) {
    ShapeModule_set_normalOffset(m, v);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::get_useMeshMaterialIndex_Injected(UnityEngine.ParticleSystem/ShapeModule&)",
              bool, shape_get_use_mesh_material_index_injected, (ModuleRef* m)) {
    return ShapeModule_get_useMeshMaterialIndex(m);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_useMeshMaterialIndex_Injected(UnityEngine.ParticleSystem/ShapeModule&,System.Boolean)",
              void, shape_set_use_mesh_material_index_injected, (ModuleRef* m, bool v)) {
    ShapeModule_set_useMeshMaterialIndex(m, v);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::get_meshMaterialIndex_Injected(UnityEngine.ParticleSystem/ShapeModule&)",
              int32_t, shape_get_mesh_material_index_injected, (ModuleRef* m)) {
    return ShapeModule_get_meshMaterialIndex(m);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_meshMaterialIndex_Injected(UnityEngine.ParticleSystem/ShapeModule&,System.Int32)",
              void, shape_set_mesh_material_index_injected, (ModuleRef* m, int32_t v)) {
    ShapeModule_set_meshMaterialIndex(m, v);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::get_useMeshColors_Injected(UnityEngine.ParticleSystem/ShapeModule&)",
              bool, shape_get_use_mesh_colors_injected, (ModuleRef* m)) {
    return ShapeModule_get_useMeshColors(m);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_useMeshColors_Injected(UnityEngine.ParticleSystem/ShapeModule&,System.Boolean)",
              void, shape_set_use_mesh_colors_injected, (ModuleRef* m, bool v)) {
    ShapeModule_set_useMeshColors(m, v);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_radius_Injected(UnityEngine.ParticleSystem/ShapeModule&,System.Single)",
              void, shape_set_radius_injected, (ModuleRef* m, float v)) {
    ShapeModule_set_radius(m, v);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_angle_Injected(UnityEngine.ParticleSystem/ShapeModule&,System.Single)",
              void, shape_set_angle_injected, (ModuleRef* m, float v)) {
    ShapeModule_set_angle(m, v);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_length_Injected(UnityEngine.ParticleSystem/ShapeModule&,System.Single)",
              void, shape_set_length_injected, (ModuleRef* m, float v)) {
    ShapeModule_set_length(m, v);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_arc_Injected(UnityEngine.ParticleSystem/ShapeModule&,System.Single)",
              void, shape_set_arc_injected, (ModuleRef* m, float v)) {
    ShapeModule_set_arc(m, v);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_randomDirectionAmount_Injected(UnityEngine.ParticleSystem/ShapeModule&,System.Single)",
              void, shape_set_random_direction_injected, (ModuleRef* m, float v)) {
    ShapeModule_set_randomDirectionAmount(m, v);
}

#define PS_SHAPE_VEC(prop, field)                                                                                  \
    RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::get_" #prop                                            \
                  "_Injected(UnityEngine.ParticleSystem/ShapeModule&,UnityEngine.Vector3&)",                      \
                  void, shape_get_##prop, (ModuleRef * m, Vector3 * out)) {                                       \
        if (!out) return;                                                                                         \
        ParticleSystem* ps = sys(m);                                                                              \
        *out = ps ? ps->cfg().shape.field : Vector3{0, 0, 0};                                                     \
    }                                                                                                             \
    RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_" #prop                                            \
                  "_Injected(UnityEngine.ParticleSystem/ShapeModule&,UnityEngine.Vector3&)",                      \
                  void, shape_set_##prop, (ModuleRef * m, Vector3 * in)) {                                        \
        if (ParticleSystem* ps = for_write(m); ps && in) ps->edit().shape.field = *in;                            \
    }

PS_SHAPE_VEC(position, position)
PS_SHAPE_VEC(rotation, rotation)
PS_SHAPE_VEC(scale, scale)

#undef PS_SHAPE_VEC

RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::get_spriteRenderer_Injected(UnityEngine.ParticleSystem/ShapeModule&)",
              intptr_t, shape_get_sprite_renderer, (ModuleRef * m)) {
    static const bool direct = module_getter_returns_wrapper("ShapeModule", "get_spriteRenderer_Injected", 1);
    ParticleSystem* ps = sys(m);
    return ps ? return_module_object(find_object(ps->cfg().shape.sprite_renderer_id), direct) : 0;
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_spriteRenderer_Injected(UnityEngine.ParticleSystem/ShapeModule&,System.IntPtr)",
              void, shape_set_sprite_renderer, (ModuleRef * m, intptr_t r)) {
    if (ParticleSystem* ps = for_write(m)) {
        auto* sr = object_cast<render::SpriteRenderer>(r);
        ps->edit().shape.sprite_renderer_id = sr ? sr->instance_id : 0;
    }
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::get_sprite_Injected(UnityEngine.ParticleSystem/ShapeModule&)",
              intptr_t, shape_get_sprite, (ModuleRef * m)) {
    static const bool direct = module_getter_returns_wrapper("ShapeModule", "get_sprite_Injected", 1);
    ParticleSystem* ps = sys(m);
    return ps ? return_module_object(find_object(ps->cfg().shape.sprite_id), direct) : 0;
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_sprite_Injected(UnityEngine.ParticleSystem/ShapeModule&,System.IntPtr)",
              void, shape_set_sprite, (ModuleRef * m, intptr_t s)) {
    if (ParticleSystem* ps = for_write(m)) {
        auto* sp = object_cast<render::Sprite>(s);
        ps->edit().shape.sprite_id = sp ? sp->instance_id : 0;
    }
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::get_texture_Injected(UnityEngine.ParticleSystem/ShapeModule&)",
              intptr_t, shape_get_texture, (ModuleRef * m)) {
    static const bool direct = module_getter_returns_wrapper("ShapeModule", "get_texture_Injected", 1);
    ParticleSystem* ps = sys(m);
    return ps ? return_module_object(find_object(ps->cfg().shape.texture_id), direct) : 0;
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_texture_Injected(UnityEngine.ParticleSystem/ShapeModule&,System.IntPtr)",
              void, shape_set_texture, (ModuleRef * m, intptr_t t)) {
    // Texture-clipped emission is not simulated; the texture is kept for its getter.
    if (ParticleSystem* ps = for_write(m)) {
        Object* o = object_from_ptr(t);
        ps->edit().shape.texture_id = o ? o->instance_id : 0;
    }
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::get_mesh_Injected(UnityEngine.ParticleSystem/ShapeModule&)",
              intptr_t, shape_get_mesh, (ModuleRef * m)) {
    static const bool direct = module_getter_returns_wrapper("ShapeModule", "get_mesh_Injected", 1);
    ParticleSystem* ps = sys(m);
    return ps ? return_module_object(find_object(ps->cfg().shape.mesh_id), direct) : 0;
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_mesh_Injected(UnityEngine.ParticleSystem/ShapeModule&,System.IntPtr)",
              void, shape_set_mesh, (ModuleRef * m, intptr_t mesh)) {
    if (ParticleSystem* ps = for_write(m)) {
        auto* obj = object_cast<render::Mesh>(mesh);
        ps->edit().shape.mesh_id = obj ? obj->instance_id : 0;
    }
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_mesh_Injected(UnityEngine.ParticleSystem/ShapeModule&,UnityEngine.Mesh)",
              void, shape_set_mesh_2020, (ModuleRef * m, Il2CppObject* mesh)) {
    shape_set_mesh(m, managed::cached_ptr(mesh));
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::get_mesh()", Il2CppObject*, shape_get_mesh_direct,
              (ModuleRef * m)) {
    ParticleSystem* ps = sys(m);
    return ps ? managed::wrapper_of(find_object(ps->cfg().shape.mesh_id)) : nullptr;
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_mesh(UnityEngine.Mesh)", void, shape_set_mesh_direct,
              (ModuleRef * m, Il2CppObject* mesh)) {
    shape_set_mesh(m, managed::cached_ptr(mesh));
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::get_meshRenderer_Injected(UnityEngine.ParticleSystem/ShapeModule&)",
              intptr_t, shape_get_mesh_renderer, (ModuleRef * m)) {
    static const bool direct = module_getter_returns_wrapper("ShapeModule", "get_meshRenderer_Injected", 1);
    ParticleSystem* ps = sys(m);
    return ps ? return_module_object(find_object(ps->cfg().shape.mesh_renderer_id), direct) : 0;
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_meshRenderer_Injected(UnityEngine.ParticleSystem/ShapeModule&,System.IntPtr)",
              void, shape_set_mesh_renderer, (ModuleRef * m, intptr_t r)) {
    if (ParticleSystem* ps = for_write(m)) {
        auto* mr = object_cast<render::MeshRenderer>(r);
        ps->edit().shape.mesh_renderer_id = mr ? mr->instance_id : 0;
    }
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_meshRenderer_Injected(UnityEngine.ParticleSystem/ShapeModule&,UnityEngine.MeshRenderer)",
              void, shape_set_mesh_renderer_2020, (ModuleRef * m, Il2CppObject* r)) {
    shape_set_mesh_renderer(m, managed::cached_ptr(r));
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::get_meshRenderer()", Il2CppObject*,
              shape_get_mesh_renderer_direct, (ModuleRef * m)) {
    ParticleSystem* ps = sys(m);
    return ps ? managed::wrapper_of(find_object(ps->cfg().shape.mesh_renderer_id)) : nullptr;
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_meshRenderer(UnityEngine.MeshRenderer)", void,
              shape_set_mesh_renderer_direct, (ModuleRef * m, Il2CppObject* r)) {
    shape_set_mesh_renderer(m, managed::cached_ptr(r));
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::get_skinnedMeshRenderer_Injected(UnityEngine.ParticleSystem/ShapeModule&)",
              intptr_t, shape_get_skinned_mesh_renderer, (ModuleRef * m)) {
    static const bool direct = module_getter_returns_wrapper("ShapeModule", "get_skinnedMeshRenderer_Injected", 1);
    ParticleSystem* ps = sys(m);
    return ps ? return_module_object(find_object(ps->cfg().shape.skinned_mesh_renderer_id), direct) : 0;
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_skinnedMeshRenderer_Injected(UnityEngine.ParticleSystem/ShapeModule&,System.IntPtr)",
              void, shape_set_skinned_mesh_renderer, (ModuleRef * m, intptr_t r)) {
    if (ParticleSystem* ps = for_write(m)) {
        auto* smr = object_cast<render::SkinnedMeshRenderer>(r);
        ps->edit().shape.skinned_mesh_renderer_id = smr ? smr->instance_id : 0;
    }
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_skinnedMeshRenderer_Injected(UnityEngine.ParticleSystem/ShapeModule&,UnityEngine.SkinnedMeshRenderer)",
              void, shape_set_skinned_mesh_renderer_2020, (ModuleRef * m, Il2CppObject* r)) {
    shape_set_skinned_mesh_renderer(m, managed::cached_ptr(r));
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::get_skinnedMeshRenderer()", Il2CppObject*,
              shape_get_skinned_mesh_renderer_direct, (ModuleRef * m)) {
    ParticleSystem* ps = sys(m);
    return ps ? managed::wrapper_of(find_object(ps->cfg().shape.skinned_mesh_renderer_id)) : nullptr;
}
RADICAL_ICALL("UnityEngine.ParticleSystem/ShapeModule::set_skinnedMeshRenderer(UnityEngine.SkinnedMeshRenderer)", void,
              shape_set_skinned_mesh_renderer_direct, (ModuleRef * m, Il2CppObject* r)) {
    shape_set_skinned_mesh_renderer(m, managed::cached_ptr(r));
}

// --- Other modules ----------------------------------------------------------------------------------------------------

#define PS_OPT_MODULE_PROP(module, member, prop, getter_type, arg, expr_get, stmt_set, def)                        \
    RADICAL_ICALL("UnityEngine.ParticleSystem/" #module "::get_" #prop "()", getter_type,                         \
                  module##_get_##prop, (ModuleRef * m)) {                                                         \
        ParticleSystem* ps = sys(m);                                                                              \
        if (!ps) return def;                                                                                      \
        const auto& v = ps->cfg().member.get();                                                                   \
        return expr_get;                                                                                          \
    }                                                                                                             \
    RADICAL_ICALL("UnityEngine.ParticleSystem/" #module "::set_" #prop "(" arg ")", void, module##_set_##prop,    \
                  (ModuleRef * m, getter_type x)) {                                                               \
        if (ParticleSystem* ps = for_write(m)) {                                                                  \
            auto& v = ps->edit().member.ensure();                                                                 \
            stmt_set;                                                                                             \
        }                                                                                                         \
    }

#define PS_OPT_CURVE(module, member, prop, field, slot_base)                                                        \
    RADICAL_ICALL("UnityEngine.ParticleSystem/" #module "::get_" #prop                                              \
                  "Blittable_Injected(UnityEngine.ParticleSystem/" #module                                          \
                  "&,UnityEngine.ParticleSystem/MinMaxCurveBlittable&)",                                            \
                  void, module##_get_##prop##_curve, (ModuleRef * m, MinMaxCurveBlittable * out)) {                 \
        if (!out) return;                                                                                           \
        std::memset(out, 0, sizeof *out);                                                                           \
        if (ParticleSystem* ps = sys(m)) to_blittable(*ps, slot_base, ps->cfg().member.get().field, out);           \
    }                                                                                                               \
    RADICAL_ICALL("UnityEngine.ParticleSystem/" #module "::set_" #prop                                              \
                  "Blittable_Injected(UnityEngine.ParticleSystem/" #module                                          \
                  "&,UnityEngine.ParticleSystem/MinMaxCurveBlittable&)",                                            \
                  void, module##_set_##prop##_curve, (ModuleRef * m, MinMaxCurveBlittable * in)) {                  \
        if (ParticleSystem* ps = for_write(m)) from_blittable(ps, slot_base, in, ps->edit().member.ensure().field); \
    }

#define PS_OPT_GRADIENT(module, member, prop, field, slot_base)                                                     \
    RADICAL_ICALL("UnityEngine.ParticleSystem/" #module "::get_" #prop                                              \
                  "Blittable_Injected(UnityEngine.ParticleSystem/" #module                                          \
                  "&,UnityEngine.ParticleSystem/MinMaxGradientBlittable&)",                                         \
                  void, module##_get_##prop##_grad, (ModuleRef * m, MinMaxGradientBlittable * out)) {               \
        if (!out) return;                                                                                           \
        std::memset(out, 0, sizeof *out);                                                                           \
        if (ParticleSystem* ps = sys(m)) to_blittable_gradient(*ps, slot_base, ps->cfg().member.get().field, out);  \
    }                                                                                                               \
    RADICAL_ICALL("UnityEngine.ParticleSystem/" #module "::set_" #prop                                              \
                  "Blittable_Injected(UnityEngine.ParticleSystem/" #module                                          \
                  "&,UnityEngine.ParticleSystem/MinMaxGradientBlittable&)",                                         \
                  void, module##_set_##prop##_grad, (ModuleRef * m, MinMaxGradientBlittable * in)) {                \
        if (ParticleSystem* ps = for_write(m))                                                                      \
            from_blittable_gradient(ps, slot_base, in, ps->edit().member.ensure().field);                           \
    }

#define PS_OPT_VEC2(module, member, prop, field)                                                                    \
    RADICAL_ICALL("UnityEngine.ParticleSystem/" #module "::get_" #prop                                              \
                  "_Injected(UnityEngine.ParticleSystem/" #module "&,UnityEngine.Vector2&)",                        \
                  void, module##_get_##prop, (ModuleRef * m, Vector2 * out)) {                                      \
        if (!out) return;                                                                                           \
        ParticleSystem* ps = sys(m);                                                                                \
        *out = ps ? ps->cfg().member.get().field : Vector2{0, 0};                                                   \
    }                                                                                                               \
    RADICAL_ICALL("UnityEngine.ParticleSystem/" #module "::set_" #prop                                              \
                  "_Injected(UnityEngine.ParticleSystem/" #module "&,UnityEngine.Vector2&)",                        \
                  void, module##_set_##prop, (ModuleRef * m, Vector2 * in)) {                                       \
        if (ParticleSystem* ps = for_write(m); ps && in) ps->edit().member.ensure().field = *in;                    \
    }

// VelocityOverLifetimeModule.
PS_OPT_MODULE_PROP(VelocityOverLifetimeModule, velocity, enabled, bool, "System.Boolean", v.enabled, v.enabled = x,
                   false)
PS_OPT_MODULE_PROP(VelocityOverLifetimeModule, velocity, space, int32_t, "UnityEngine.ParticleSystemSimulationSpace",
                   v.world_space ? 1 : 0, v.world_space = (x == 1), 0)
PS_OPT_MODULE_PROP(VelocityOverLifetimeModule, velocity, xMultiplier, float, "System.Single", multiplier(v.x),
                   set_multiplier(v.x, x), 0.0f)
PS_OPT_MODULE_PROP(VelocityOverLifetimeModule, velocity, yMultiplier, float, "System.Single", multiplier(v.y),
                   set_multiplier(v.y, x), 0.0f)
PS_OPT_MODULE_PROP(VelocityOverLifetimeModule, velocity, zMultiplier, float, "System.Single", multiplier(v.z),
                   set_multiplier(v.z, x), 0.0f)
PS_OPT_MODULE_PROP(VelocityOverLifetimeModule, velocity, orbitalXMultiplier, float, "System.Single",
                   multiplier(v.orbital_x), set_multiplier(v.orbital_x, x), 0.0f)
PS_OPT_MODULE_PROP(VelocityOverLifetimeModule, velocity, orbitalYMultiplier, float, "System.Single",
                   multiplier(v.orbital_y), set_multiplier(v.orbital_y, x), 0.0f)
PS_OPT_MODULE_PROP(VelocityOverLifetimeModule, velocity, orbitalZMultiplier, float, "System.Single",
                   multiplier(v.orbital_z), set_multiplier(v.orbital_z, x), 0.0f)
PS_OPT_MODULE_PROP(VelocityOverLifetimeModule, velocity, orbitalOffsetXMultiplier, float, "System.Single",
                   multiplier(v.offset_x), set_multiplier(v.offset_x, x), 0.0f)
PS_OPT_MODULE_PROP(VelocityOverLifetimeModule, velocity, orbitalOffsetYMultiplier, float, "System.Single",
                   multiplier(v.offset_y), set_multiplier(v.offset_y, x), 0.0f)
PS_OPT_MODULE_PROP(VelocityOverLifetimeModule, velocity, orbitalOffsetZMultiplier, float, "System.Single",
                   multiplier(v.offset_z), set_multiplier(v.offset_z, x), 0.0f)
PS_OPT_MODULE_PROP(VelocityOverLifetimeModule, velocity, radialMultiplier, float, "System.Single", multiplier(v.radial),
                   set_multiplier(v.radial, x), 0.0f)
PS_OPT_MODULE_PROP(VelocityOverLifetimeModule, velocity, speedModifierMultiplier, float, "System.Single",
                   multiplier(v.speed_modifier), set_multiplier(v.speed_modifier, x), 1.0f)
PS_OPT_CURVE(VelocityOverLifetimeModule, velocity, x, x, kSlotVelX)
PS_OPT_CURVE(VelocityOverLifetimeModule, velocity, y, y, kSlotVelY)
PS_OPT_CURVE(VelocityOverLifetimeModule, velocity, z, z, kSlotVelZ)
PS_OPT_CURVE(VelocityOverLifetimeModule, velocity, orbitalX, orbital_x, kSlotVelOrbX)
PS_OPT_CURVE(VelocityOverLifetimeModule, velocity, orbitalY, orbital_y, kSlotVelOrbY)
PS_OPT_CURVE(VelocityOverLifetimeModule, velocity, orbitalZ, orbital_z, kSlotVelOrbZ)
PS_OPT_CURVE(VelocityOverLifetimeModule, velocity, orbitalOffsetX, offset_x, kSlotVelOffX)
PS_OPT_CURVE(VelocityOverLifetimeModule, velocity, orbitalOffsetY, offset_y, kSlotVelOffY)
PS_OPT_CURVE(VelocityOverLifetimeModule, velocity, orbitalOffsetZ, offset_z, kSlotVelOffZ)
PS_OPT_CURVE(VelocityOverLifetimeModule, velocity, radial, radial, kSlotVelRadial)
PS_OPT_CURVE(VelocityOverLifetimeModule, velocity, speedModifier, speed_modifier, kSlotVelSpeedMod)

// LimitVelocityOverLifetimeModule.
PS_OPT_MODULE_PROP(LimitVelocityOverLifetimeModule, limit_velocity, enabled, bool, "System.Boolean", v.enabled,
                   v.enabled = x, false)
PS_OPT_MODULE_PROP(LimitVelocityOverLifetimeModule, limit_velocity, separateAxes, bool, "System.Boolean",
                   v.separate_axes, v.separate_axes = x, false)
PS_OPT_MODULE_PROP(LimitVelocityOverLifetimeModule, limit_velocity, space, int32_t,
                   "UnityEngine.ParticleSystemSimulationSpace", v.world_space ? 1 : 0, v.world_space = (x == 1), 0)
PS_OPT_MODULE_PROP(LimitVelocityOverLifetimeModule, limit_velocity, dampen, float, "System.Single", v.dampen,
                   v.dampen = x, 0.0f)
PS_OPT_MODULE_PROP(LimitVelocityOverLifetimeModule, limit_velocity, limitMultiplier, float, "System.Single",
                   multiplier(v.magnitude), set_multiplier(v.magnitude, x), 1.0f)
PS_OPT_MODULE_PROP(LimitVelocityOverLifetimeModule, limit_velocity, limitXMultiplier, float, "System.Single",
                   multiplier(v.x), set_multiplier(v.x, x), 1.0f)
PS_OPT_MODULE_PROP(LimitVelocityOverLifetimeModule, limit_velocity, limitYMultiplier, float, "System.Single",
                   multiplier(v.y), set_multiplier(v.y, x), 1.0f)
PS_OPT_MODULE_PROP(LimitVelocityOverLifetimeModule, limit_velocity, limitZMultiplier, float, "System.Single",
                   multiplier(v.z), set_multiplier(v.z, x), 1.0f)
PS_OPT_MODULE_PROP(LimitVelocityOverLifetimeModule, limit_velocity, dragMultiplier, float, "System.Single",
                   multiplier(v.drag), set_multiplier(v.drag, x), 0.0f)
PS_OPT_MODULE_PROP(LimitVelocityOverLifetimeModule, limit_velocity, multiplyDragByParticleSize, bool, "System.Boolean",
                   v.multiply_drag_by_size, v.multiply_drag_by_size = x, true)
PS_OPT_MODULE_PROP(LimitVelocityOverLifetimeModule, limit_velocity, multiplyDragByParticleVelocity, bool,
                   "System.Boolean", v.multiply_drag_by_velocity, v.multiply_drag_by_velocity = x, true)
PS_OPT_CURVE(LimitVelocityOverLifetimeModule, limit_velocity, limit, magnitude, kSlotLimMag)
PS_OPT_CURVE(LimitVelocityOverLifetimeModule, limit_velocity, limitX, x, kSlotLimX)
PS_OPT_CURVE(LimitVelocityOverLifetimeModule, limit_velocity, limitY, y, kSlotLimY)
PS_OPT_CURVE(LimitVelocityOverLifetimeModule, limit_velocity, limitZ, z, kSlotLimZ)
PS_OPT_CURVE(LimitVelocityOverLifetimeModule, limit_velocity, drag, drag, kSlotLimDrag)

// ForceOverLifetimeModule.
PS_OPT_MODULE_PROP(ForceOverLifetimeModule, force, enabled, bool, "System.Boolean", v.enabled, v.enabled = x, false)
PS_OPT_MODULE_PROP(ForceOverLifetimeModule, force, space, int32_t, "UnityEngine.ParticleSystemSimulationSpace",
                   v.world_space ? 1 : 0, v.world_space = (x == 1), 0)
PS_OPT_MODULE_PROP(ForceOverLifetimeModule, force, randomized, bool, "System.Boolean", v.randomize_per_frame,
                   v.randomize_per_frame = x, false)
PS_OPT_MODULE_PROP(ForceOverLifetimeModule, force, xMultiplier, float, "System.Single", multiplier(v.x),
                   set_multiplier(v.x, x), 0.0f)
PS_OPT_MODULE_PROP(ForceOverLifetimeModule, force, yMultiplier, float, "System.Single", multiplier(v.y),
                   set_multiplier(v.y, x), 0.0f)
PS_OPT_MODULE_PROP(ForceOverLifetimeModule, force, zMultiplier, float, "System.Single", multiplier(v.z),
                   set_multiplier(v.z, x), 0.0f)
PS_OPT_CURVE(ForceOverLifetimeModule, force, x, x, kSlotForceX)
PS_OPT_CURVE(ForceOverLifetimeModule, force, y, y, kSlotForceY)
PS_OPT_CURVE(ForceOverLifetimeModule, force, z, z, kSlotForceZ)

// InheritVelocityModule.
PS_OPT_MODULE_PROP(InheritVelocityModule, inherit_velocity, enabled, bool, "System.Boolean", v.enabled, v.enabled = x,
                   false)
PS_OPT_MODULE_PROP(InheritVelocityModule, inherit_velocity, mode, int32_t,
                   "UnityEngine.ParticleSystemInheritVelocityMode", v.mode, v.mode = x, 0)
PS_OPT_MODULE_PROP(InheritVelocityModule, inherit_velocity, curveMultiplier, float, "System.Single",
                   multiplier(v.curve), set_multiplier(v.curve, x), 0.0f)
PS_OPT_CURVE(InheritVelocityModule, inherit_velocity, curve, curve, kSlotInheritCurve)

// ColorOverLifetimeModule & ColorBySpeedModule.
PS_OPT_MODULE_PROP(ColorOverLifetimeModule, color, enabled, bool, "System.Boolean", v.enabled, v.enabled = x, false)
PS_OPT_GRADIENT(ColorOverLifetimeModule, color, color, gradient, kGradSlotColorOverLifetime)
PS_OPT_MODULE_PROP(ColorBySpeedModule, color_by_speed, enabled, bool, "System.Boolean", v.enabled, v.enabled = x, false)
PS_OPT_GRADIENT(ColorBySpeedModule, color_by_speed, color, gradient, kGradSlotColorBySpeed)
PS_OPT_VEC2(ColorBySpeedModule, color_by_speed, range, range)

// SizeOverLifetimeModule & SizeBySpeedModule.
PS_OPT_MODULE_PROP(SizeOverLifetimeModule, size, enabled, bool, "System.Boolean", v.enabled, v.enabled = x, false)
PS_OPT_MODULE_PROP(SizeOverLifetimeModule, size, sizeMultiplier, float, "System.Single", multiplier(v.x),
                   set_multiplier(v.x, x), 0.0f)
PS_OPT_MODULE_PROP(SizeOverLifetimeModule, size, xMultiplier, float, "System.Single", multiplier(v.x),
                   set_multiplier(v.x, x), 0.0f)
PS_OPT_MODULE_PROP(SizeOverLifetimeModule, size, yMultiplier, float, "System.Single", multiplier(v.y),
                   set_multiplier(v.y, x), 0.0f)
PS_OPT_MODULE_PROP(SizeOverLifetimeModule, size, zMultiplier, float, "System.Single", multiplier(v.z),
                   set_multiplier(v.z, x), 0.0f)
PS_OPT_MODULE_PROP(SizeOverLifetimeModule, size, separateAxes, bool, "System.Boolean", v.separate_axes,
                   v.separate_axes = x, false)
PS_OPT_CURVE(SizeOverLifetimeModule, size, size, x, kSlotSizeX)
PS_OPT_CURVE(SizeOverLifetimeModule, size, x, x, kSlotSizeX)
PS_OPT_CURVE(SizeOverLifetimeModule, size, y, y, kSlotSizeY)
PS_OPT_CURVE(SizeOverLifetimeModule, size, z, z, kSlotSizeZ)

PS_OPT_MODULE_PROP(SizeBySpeedModule, size_by_speed, enabled, bool, "System.Boolean", v.enabled, v.enabled = x, false)
PS_OPT_MODULE_PROP(SizeBySpeedModule, size_by_speed, sizeMultiplier, float, "System.Single", multiplier(v.x),
                   set_multiplier(v.x, x), 0.0f)
PS_OPT_MODULE_PROP(SizeBySpeedModule, size_by_speed, xMultiplier, float, "System.Single", multiplier(v.x),
                   set_multiplier(v.x, x), 0.0f)
PS_OPT_MODULE_PROP(SizeBySpeedModule, size_by_speed, yMultiplier, float, "System.Single", multiplier(v.y),
                   set_multiplier(v.y, x), 0.0f)
PS_OPT_MODULE_PROP(SizeBySpeedModule, size_by_speed, zMultiplier, float, "System.Single", multiplier(v.z),
                   set_multiplier(v.z, x), 0.0f)
PS_OPT_MODULE_PROP(SizeBySpeedModule, size_by_speed, separateAxes, bool, "System.Boolean", v.separate_axes,
                   v.separate_axes = x, false)
PS_OPT_CURVE(SizeBySpeedModule, size_by_speed, size, x, kSlotSizeSpeedX)
PS_OPT_CURVE(SizeBySpeedModule, size_by_speed, x, x, kSlotSizeSpeedX)
PS_OPT_CURVE(SizeBySpeedModule, size_by_speed, y, y, kSlotSizeSpeedY)
PS_OPT_CURVE(SizeBySpeedModule, size_by_speed, z, z, kSlotSizeSpeedZ)
PS_OPT_VEC2(SizeBySpeedModule, size_by_speed, range, range)

// RotationOverLifetimeModule & RotationBySpeedModule.
PS_OPT_MODULE_PROP(RotationOverLifetimeModule, rotation, enabled, bool, "System.Boolean", v.enabled, v.enabled = x,
                   false)
PS_OPT_MODULE_PROP(RotationOverLifetimeModule, rotation, separateAxes, bool, "System.Boolean", v.separate_axes,
                   v.separate_axes = x, false)
PS_OPT_MODULE_PROP(RotationOverLifetimeModule, rotation, xMultiplier, float, "System.Single", multiplier(v.x),
                   set_multiplier(v.x, x), 0.0f)
PS_OPT_MODULE_PROP(RotationOverLifetimeModule, rotation, yMultiplier, float, "System.Single", multiplier(v.y),
                   set_multiplier(v.y, x), 0.0f)
PS_OPT_MODULE_PROP(RotationOverLifetimeModule, rotation, zMultiplier, float, "System.Single", multiplier(v.z),
                   set_multiplier(v.z, x), 0.0f)
PS_OPT_CURVE(RotationOverLifetimeModule, rotation, x, x, kSlotRotX)
PS_OPT_CURVE(RotationOverLifetimeModule, rotation, y, y, kSlotRotY)
PS_OPT_CURVE(RotationOverLifetimeModule, rotation, z, z, kSlotRotZ)

PS_OPT_MODULE_PROP(RotationBySpeedModule, rotation_by_speed, enabled, bool, "System.Boolean", v.enabled, v.enabled = x,
                   false)
PS_OPT_MODULE_PROP(RotationBySpeedModule, rotation_by_speed, separateAxes, bool, "System.Boolean", v.separate_axes,
                   v.separate_axes = x, false)
PS_OPT_MODULE_PROP(RotationBySpeedModule, rotation_by_speed, xMultiplier, float, "System.Single", multiplier(v.x),
                   set_multiplier(v.x, x), 0.0f)
PS_OPT_MODULE_PROP(RotationBySpeedModule, rotation_by_speed, yMultiplier, float, "System.Single", multiplier(v.y),
                   set_multiplier(v.y, x), 0.0f)
PS_OPT_MODULE_PROP(RotationBySpeedModule, rotation_by_speed, zMultiplier, float, "System.Single", multiplier(v.z),
                   set_multiplier(v.z, x), 0.0f)
PS_OPT_CURVE(RotationBySpeedModule, rotation_by_speed, x, x, kSlotRotSpeedX)
PS_OPT_CURVE(RotationBySpeedModule, rotation_by_speed, y, y, kSlotRotSpeedY)
PS_OPT_CURVE(RotationBySpeedModule, rotation_by_speed, z, z, kSlotRotSpeedZ)
PS_OPT_VEC2(RotationBySpeedModule, rotation_by_speed, range, range)

PS_OPT_MODULE_PROP(NoiseModule, noise, enabled, bool, "System.Boolean", v.enabled, v.enabled = x, false)
PS_OPT_MODULE_PROP(TextureSheetAnimationModule, texture_sheet, enabled, bool, "System.Boolean", v.enabled,
                   v.enabled = x, false)
PS_OPT_MODULE_PROP(TextureSheetAnimationModule, texture_sheet, mode, int32_t,
                   "UnityEngine.ParticleSystemAnimationMode", v.mode, v.mode = x, 0)
PS_OPT_MODULE_PROP(TextureSheetAnimationModule, texture_sheet, cycleCount, int32_t, "System.Int32",
                   std::max(1, int32_t(std::lround(v.cycles))), v.cycles = float(std::max(1, x)), 1)
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/TextureSheetAnimationModule::get_cycleCount_Injected(UnityEngine.ParticleSystem/"
    "TextureSheetAnimationModule&)",
    int32_t, sheet_get_cycle_count_injected, (ModuleRef* m)) {
    return TextureSheetAnimationModule_get_cycleCount(m);
}
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/TextureSheetAnimationModule::set_cycleCount_Injected(UnityEngine.ParticleSystem/"
    "TextureSheetAnimationModule&,System.Int32)",
    void, sheet_set_cycle_count_injected, (ModuleRef* m, int32_t x)) {
    TextureSheetAnimationModule_set_cycleCount(m, x);
}
PS_OPT_MODULE_PROP(SubEmittersModule, sub_emitters, enabled, bool, "System.Boolean", v.enabled, v.enabled = x, false)

// Helper macro registering both Unity 6 direct and Unity 2020 *_Injected scalar accessors for optional modules.
#define PS_OPT_MODULE_PROP_BOTH(module, member, prop, getter_type, arg, expr_get, stmt_set, def)                 \
    PS_OPT_MODULE_PROP(module, member, prop, getter_type, arg, expr_get, stmt_set, def)                           \
    RADICAL_ICALL("UnityEngine.ParticleSystem/" #module "::get_" #prop "_Injected(UnityEngine.ParticleSystem/"    \
                  #module "&)",                                                                                   \
                  getter_type, module##_get_##prop##_injected, (ModuleRef* m)) {                                  \
        return module##_get_##prop(m);                                                                            \
    }                                                                                                             \
    RADICAL_ICALL("UnityEngine.ParticleSystem/" #module "::set_" #prop "_Injected(UnityEngine.ParticleSystem/"    \
                  #module "&," arg ")",                                                                           \
                  void, module##_set_##prop##_injected, (ModuleRef* m, getter_type x)) {                          \
        module##_set_##prop(m, x);                                                                                \
    }

#define PS_OPT_CURVE_2020(module, member, prop, field, slot_base)                                                 \
    RADICAL_ICALL("UnityEngine.ParticleSystem/" #module "::get_" #prop                                            \
                  "_Injected(UnityEngine.ParticleSystem/" #module "&,UnityEngine.ParticleSystem/MinMaxCurve&)",   \
                  void, module##_get_##prop##_curve_2020, (ModuleRef* m, ManagedMinMaxCurve* out)) {              \
        if (!out) return;                                                                                         \
        if (ParticleSystem* ps = sys(m)) to_managed_curve(ps->cfg().member.get().field, out);                     \
        else std::memset(out, 0, sizeof *out);                                                                    \
    }                                                                                                             \
    RADICAL_ICALL("UnityEngine.ParticleSystem/" #module "::set_" #prop                                            \
                  "_Injected(UnityEngine.ParticleSystem/" #module "&,UnityEngine.ParticleSystem/MinMaxCurve&)",   \
                  void, module##_set_##prop##_curve_2020, (ModuleRef* m, ManagedMinMaxCurve* in)) {               \
        if (ParticleSystem* ps = for_write(m))                                                                    \
            from_managed_curve(ps, slot_base, in, ps->edit().member.ensure().field);                              \
    }

// CollisionModule (2D World collisions simulated in runtime/particles/simulate.cpp).
PS_OPT_MODULE_PROP_BOTH(CollisionModule, collision, enabled, bool, "System.Boolean", v.enabled, v.enabled = x, false)
PS_OPT_MODULE_PROP_BOTH(CollisionModule, collision, type, int32_t, "UnityEngine.ParticleSystemCollisionType", v.type,
                        v.type = x, 0)
PS_OPT_MODULE_PROP_BOTH(CollisionModule, collision, mode, int32_t, "UnityEngine.ParticleSystemCollisionMode", v.mode,
                        v.mode = x, 0)
PS_OPT_MODULE_PROP_BOTH(CollisionModule, collision, quality, int32_t, "UnityEngine.ParticleSystemCollisionQuality",
                        v.quality, v.quality = x, 0)
PS_OPT_MODULE_PROP_BOTH(CollisionModule, collision, voxelSize, float, "System.Single", v.voxel_size, v.voxel_size = x,
                        0.5f)
PS_OPT_MODULE_PROP_BOTH(CollisionModule, collision, radiusScale, float, "System.Single", v.radius_scale,
                        v.radius_scale = x, 1.0f)
PS_OPT_MODULE_PROP_BOTH(CollisionModule, collision, sendCollisionMessages, bool, "System.Boolean",
                        v.send_collision_messages, v.send_collision_messages = x, false)
PS_OPT_MODULE_PROP_BOTH(CollisionModule, collision, enableDynamicColliders, bool, "System.Boolean",
                        v.enable_dynamic_colliders, v.enable_dynamic_colliders = x, true)
PS_OPT_MODULE_PROP_BOTH(CollisionModule, collision, enableInteriorCollisions, bool, "System.Boolean",
                        v.interior_collisions, v.interior_collisions = x, false)
PS_OPT_MODULE_PROP_BOTH(CollisionModule, collision, maxCollisionShapes, int32_t, "System.Int32",
                        v.max_collision_shapes, v.max_collision_shapes = std::max(0, x), 256)
PS_OPT_MODULE_PROP_BOTH(CollisionModule, collision, minKillSpeed, float, "System.Single", v.min_kill_speed,
                        v.min_kill_speed = x, 0.0f)
PS_OPT_MODULE_PROP_BOTH(CollisionModule, collision, maxKillSpeed, float, "System.Single", v.max_kill_speed,
                        v.max_kill_speed = x, 10000.0f)
PS_OPT_MODULE_PROP_BOTH(CollisionModule, collision, colliderForce, float, "System.Single", v.collider_force,
                        v.collider_force = x, 0.0f)
PS_OPT_MODULE_PROP_BOTH(CollisionModule, collision, multiplyColliderForceByParticleSize, bool, "System.Boolean",
                        v.multiply_collider_force_by_particle_size, v.multiply_collider_force_by_particle_size = x,
                        false)
PS_OPT_MODULE_PROP_BOTH(CollisionModule, collision, multiplyColliderForceByParticleSpeed, bool, "System.Boolean",
                        v.multiply_collider_force_by_particle_speed, v.multiply_collider_force_by_particle_speed = x,
                        false)
PS_OPT_MODULE_PROP_BOTH(CollisionModule, collision, multiplyColliderForceByCollisionAngle, bool, "System.Boolean",
                        v.multiply_collider_force_by_collision_angle, v.multiply_collider_force_by_collision_angle = x,
                        false)
PS_OPT_MODULE_PROP_BOTH(CollisionModule, collision, dampenMultiplier, float, "System.Single", multiplier(v.dampen),
                        set_multiplier(v.dampen, x), 0.0f)
PS_OPT_MODULE_PROP_BOTH(CollisionModule, collision, bounceMultiplier, float, "System.Single", multiplier(v.bounce),
                        set_multiplier(v.bounce, x), 1.0f)
PS_OPT_MODULE_PROP_BOTH(CollisionModule, collision, lifetimeLossMultiplier, float, "System.Single",
                        multiplier(v.lifetime_loss), set_multiplier(v.lifetime_loss, x), 0.0f)
PS_OPT_CURVE(CollisionModule, collision, dampen, dampen, kSlotColDampen)
PS_OPT_CURVE(CollisionModule, collision, bounce, bounce, kSlotColBounce)
PS_OPT_CURVE(CollisionModule, collision, lifetimeLoss, lifetime_loss, kSlotColLifetimeLoss)
PS_OPT_CURVE_2020(CollisionModule, collision, dampen, dampen, kSlotColDampen)
PS_OPT_CURVE_2020(CollisionModule, collision, bounce, bounce, kSlotColBounce)
PS_OPT_CURVE_2020(CollisionModule, collision, lifetimeLoss, lifetime_loss, kSlotColLifetimeLoss)

// TriggerModule (2D trigger overlap & callbacks simulated in runtime/particles/simulate.cpp).
PS_OPT_MODULE_PROP_BOTH(TriggerModule, trigger, enabled, bool, "System.Boolean", v.enabled, v.enabled = x, false)
PS_OPT_MODULE_PROP_BOTH(TriggerModule, trigger, inside, int32_t, "UnityEngine.ParticleSystemOverlapAction", v.inside,
                        v.inside = x, 0)
PS_OPT_MODULE_PROP_BOTH(TriggerModule, trigger, outside, int32_t, "UnityEngine.ParticleSystemOverlapAction", v.outside,
                        v.outside = x, 0)
PS_OPT_MODULE_PROP_BOTH(TriggerModule, trigger, enter, int32_t, "UnityEngine.ParticleSystemOverlapAction", v.enter,
                        v.enter = x, 0)
PS_OPT_MODULE_PROP_BOTH(TriggerModule, trigger, exit, int32_t, "UnityEngine.ParticleSystemOverlapAction", v.exit,
                        v.exit = x, 0)
PS_OPT_MODULE_PROP_BOTH(TriggerModule, trigger, radiusScale, float, "System.Single", v.radius_scale,
                        v.radius_scale = x, 1.0f)
PS_OPT_MODULE_PROP_BOTH(TriggerModule, trigger, colliderQueryMode, int32_t,
                        "UnityEngine.ParticleSystemColliderQueryMode", v.collider_query_mode,
                        v.collider_query_mode = x, 0)

#undef PS_OPT_CURVE_2020
#undef PS_OPT_MODULE_PROP_BOTH
#undef PS_OPT_VEC2
#undef PS_OPT_GRADIENT
#undef PS_OPT_CURVE
#undef PS_OPT_MODULE_PROP
#undef PS_MODULE_PROP

RADICAL_ICALL("UnityEngine.ParticleSystem/TextureSheetAnimationModule::get_spriteCount()", int32_t, sheet_sprite_count,
              (ModuleRef * m)) {
    ParticleSystem* ps = sys(m);
    return ps && ps->cfg().texture_sheet ? int32_t(ps->cfg().texture_sheet.raw()->sprite_ids.size()) : 0;
}
RADICAL_ICALL("UnityEngine.ParticleSystem/TextureSheetAnimationModule::GetSprite_Injected(UnityEngine.ParticleSystem/TextureSheetAnimationModule&,System.Int32)",
              intptr_t, sheet_get_sprite, (ModuleRef * m, int32_t i)) {
    static const bool direct = module_getter_returns_wrapper("TextureSheetAnimationModule", "GetSprite_Injected", 2);
    ParticleSystem* ps = sys(m);
    if (!ps || !ps->cfg().texture_sheet) return 0;
    const auto& ids = ps->cfg().texture_sheet.raw()->sprite_ids;
    if (i < 0 || size_t(i) >= ids.size()) return 0;
    return return_module_object(find_object(ids[size_t(i)]), direct);
}
// UVChannelFlags: the particles carry one UV set, so every channel reads as used.
RADICAL_ICALL("UnityEngine.ParticleSystem/TextureSheetAnimationModule::get_uvChannelMask()", int32_t, sheet_uv_mask,
              (ModuleRef * m)) {
    return -1;
}
RADICAL_ICALL("UnityEngine.ParticleSystem/TextureSheetAnimationModule::set_uvChannelMask(UnityEngine.Rendering.UVChannelFlags)",
              void, sheet_set_uv_mask, (ModuleRef * m, int32_t v)) {}

RADICAL_ICALL("UnityEngine.ParticleSystem/SubEmittersModule::get_subEmittersCount()", int32_t, sub_count,
              (ModuleRef * m)) {
    ParticleSystem* ps = sys(m);
    return ps && ps->cfg().sub_emitters ? int32_t(ps->cfg().sub_emitters.raw()->emitters.size()) : 0;
}
RADICAL_ICALL("UnityEngine.ParticleSystem/SubEmittersModule::GetSubEmitterSystem_Injected(UnityEngine.ParticleSystem/SubEmittersModule&,System.Int32)",
              intptr_t, sub_get_system, (ModuleRef * m, int32_t i)) {
    static const bool direct = module_getter_returns_wrapper("SubEmittersModule", "GetSubEmitterSystem_Injected", 2);
    ParticleSystem* ps = sys(m);
    if (!ps || !ps->cfg().sub_emitters) return 0;
    const auto& em = ps->cfg().sub_emitters.raw()->emitters;
    if (i < 0 || size_t(i) >= em.size()) return 0;
    return return_module_object(find_object(em[size_t(i)].system_id), direct);
}

// Trails are not drawn: the module reads as it was serialized.
RADICAL_ICALL("UnityEngine.ParticleSystem/TrailModule::get_enabled()", bool, trail_enabled, (ModuleRef * m)) {
    ParticleSystem* ps = sys(m);
    return ps && ps->cfg().trails_enabled;
}
RADICAL_ICALL("UnityEngine.ParticleSystem/TrailModule::get_worldSpace()", bool, trail_world, (ModuleRef * m)) {
    return false;
}

// CollisionModule LayerMask & Planes.
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/CollisionModule::get_collidesWith_Injected(UnityEngine.ParticleSystem/"
    "CollisionModule&,UnityEngine.LayerMask&)",
    void, collision_get_collides_with, (ModuleRef* m, int32_t* out)) {
    if (!out) return;
    ParticleSystem* ps = sys(m);
    *out = ps ? int32_t(ps->cfg().collision.get().collides_with) : -1;
}
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/CollisionModule::set_collidesWith_Injected(UnityEngine.ParticleSystem/"
    "CollisionModule&,UnityEngine.LayerMask&)",
    void, collision_set_collides_with, (ModuleRef* m, const int32_t* in)) {
    if (ParticleSystem* ps = for_write(m); ps && in) ps->edit().collision.ensure().collides_with = uint32_t(*in);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/CollisionModule::get_planeCount()", int32_t, collision_get_plane_count,
              (ModuleRef* m)) {
    ParticleSystem* ps = sys(m);
    return ps && ps->cfg().collision ? int32_t(ps->cfg().collision.raw()->plane_ids.size()) : 0;
}
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/CollisionModule::get_planeCount_Injected(UnityEngine.ParticleSystem/CollisionModule&)",
    int32_t, collision_get_plane_count_injected, (ModuleRef* m)) {
    return collision_get_plane_count(m);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/CollisionModule::get_maxPlaneCount()", int32_t, collision_get_max_plane_count,
              (ModuleRef* m)) {
    return std::max<int32_t>(6, collision_get_plane_count(m));
}
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/CollisionModule::get_maxPlaneCount_Injected(UnityEngine.ParticleSystem/"
    "CollisionModule&)",
    int32_t, collision_get_max_plane_count_injected, (ModuleRef* m)) {
    return collision_get_max_plane_count(m);
}
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/CollisionModule::AddPlane_Injected(UnityEngine.ParticleSystem/"
    "CollisionModule&,System.IntPtr)",
    void, collision_add_plane, (ModuleRef* m, intptr_t tr)) {
    if (ParticleSystem* ps = for_write(m)) {
        Object* o = object_from_ptr(tr);
        const bool ok = o && !o->is_destroyed() &&
                        (o->class_id == ClassID::Transform || o->class_id == ClassID::RectTransform);
        ps->edit().collision.ensure().plane_ids.push_back(ok ? o->instance_id : 0);
    }
}
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/CollisionModule::AddPlane_Injected(UnityEngine.ParticleSystem/"
    "CollisionModule&,UnityEngine.Transform)",
    void, collision_add_plane_2020, (ModuleRef* m, Il2CppObject* tr)) {
    collision_add_plane(m, managed::cached_ptr(tr));
}
RADICAL_ICALL("UnityEngine.ParticleSystem/CollisionModule::AddPlane(UnityEngine.Transform)", void,
              collision_add_plane_direct, (ModuleRef* m, Il2CppObject* tr)) {
    collision_add_plane(m, managed::cached_ptr(tr));
}
RADICAL_ICALL("UnityEngine.ParticleSystem/CollisionModule::RemovePlane(System.Int32)", void, collision_remove_plane,
              (ModuleRef* m, int32_t index)) {
    if (ParticleSystem* ps = for_write(m)) {
        auto& ids = ps->edit().collision.ensure().plane_ids;
        if (index >= 0 && size_t(index) < ids.size()) ids.erase(ids.begin() + index);
    }
}
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/CollisionModule::RemovePlane_Injected(UnityEngine.ParticleSystem/"
    "CollisionModule&,System.Int32)",
    void, collision_remove_plane_injected, (ModuleRef* m, int32_t index)) {
    collision_remove_plane(m, index);
}
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/CollisionModule::RemovePlaneObject_Injected(UnityEngine.ParticleSystem/"
    "CollisionModule&,System.IntPtr)",
    void, collision_remove_plane_object, (ModuleRef* m, intptr_t tr)) {
    if (ParticleSystem* ps = for_write(m); ps && ps->cfg().collision) {
        Object* o = object_from_ptr(tr);
        if (!o) return;
        auto& ids = ps->edit().collision.ensure().plane_ids;
        ids.erase(std::remove(ids.begin(), ids.end(), o->instance_id), ids.end());
    }
}
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/CollisionModule::RemovePlaneObject_Injected(UnityEngine.ParticleSystem/"
    "CollisionModule&,UnityEngine.Transform)",
    void, collision_remove_plane_object_2020, (ModuleRef* m, Il2CppObject* tr)) {
    collision_remove_plane_object(m, managed::cached_ptr(tr));
}
RADICAL_ICALL("UnityEngine.ParticleSystem/CollisionModule::RemovePlane(UnityEngine.Transform)", void,
              collision_remove_plane_object_direct, (ModuleRef* m, Il2CppObject* tr)) {
    collision_remove_plane_object(m, managed::cached_ptr(tr));
}
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/CollisionModule::SetPlane_Injected(UnityEngine.ParticleSystem/"
    "CollisionModule&,System.Int32,System.IntPtr)",
    void, collision_set_plane, (ModuleRef* m, int32_t index, intptr_t tr)) {
    constexpr int32_t kMaxPlaneIndex = 1024;
    if (ParticleSystem* ps = for_write(m); ps && index >= 0 && index <= kMaxPlaneIndex) {
        auto& ids = ps->edit().collision.ensure().plane_ids;
        if (size_t(index) >= ids.size()) ids.resize(size_t(index) + 1, 0);
        Object* o = object_from_ptr(tr);
        const bool ok = o && !o->is_destroyed() &&
                        (o->class_id == ClassID::Transform || o->class_id == ClassID::RectTransform);
        ids[size_t(index)] = ok ? o->instance_id : 0;
    }
}
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/CollisionModule::SetPlane_Injected(UnityEngine.ParticleSystem/"
    "CollisionModule&,System.Int32,UnityEngine.Transform)",
    void, collision_set_plane_2020, (ModuleRef* m, int32_t index, Il2CppObject* tr)) {
    collision_set_plane(m, index, managed::cached_ptr(tr));
}
RADICAL_ICALL("UnityEngine.ParticleSystem/CollisionModule::SetPlane(System.Int32,UnityEngine.Transform)", void,
              collision_set_plane_direct, (ModuleRef* m, int32_t index, Il2CppObject* tr)) {
    collision_set_plane(m, index, managed::cached_ptr(tr));
}
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/CollisionModule::GetPlane_Injected(UnityEngine.ParticleSystem/"
    "CollisionModule&,System.Int32)",
    intptr_t, collision_get_plane, (ModuleRef* m, int32_t index)) {
    static const bool direct = module_getter_returns_wrapper("CollisionModule", "GetPlane_Injected", 2);
    ParticleSystem* ps = sys(m);
    if (!ps || !ps->cfg().collision) return 0;
    const auto& ids = ps->cfg().collision.raw()->plane_ids;
    if (index < 0 || size_t(index) >= ids.size()) return 0;
    return return_module_object(find_object(ids[size_t(index)]), direct);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/CollisionModule::GetPlane(System.Int32)", Il2CppObject*,
              collision_get_plane_direct, (ModuleRef* m, int32_t index)) {
    ParticleSystem* ps = sys(m);
    if (!ps || !ps->cfg().collision) return nullptr;
    const auto& ids = ps->cfg().collision.raw()->plane_ids;
    if (index < 0 || size_t(index) >= ids.size()) return nullptr;
    return managed::wrapper_of(find_object(ids[size_t(index)]));
}

// TriggerModule collider list.
RADICAL_ICALL("UnityEngine.ParticleSystem/TriggerModule::get_colliderCount()", int32_t, trigger_get_collider_count,
              (ModuleRef* m)) {
    ParticleSystem* ps = sys(m);
    return ps && ps->cfg().trigger ? int32_t(ps->cfg().trigger.raw()->collider_ids.size()) : 0;
}
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/TriggerModule::get_colliderCount_Injected(UnityEngine.ParticleSystem/TriggerModule&)",
    int32_t, trigger_get_collider_count_injected, (ModuleRef* m)) {
    return trigger_get_collider_count(m);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/TriggerModule::get_maxColliderCount()", int32_t,
              trigger_get_max_collider_count, (ModuleRef* m)) {
    return std::max<int32_t>(6, trigger_get_collider_count(m));
}
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/TriggerModule::get_maxColliderCount_Injected(UnityEngine.ParticleSystem/"
    "TriggerModule&)",
    int32_t, trigger_get_max_collider_count_injected, (ModuleRef* m)) {
    return trigger_get_max_collider_count(m);
}
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/TriggerModule::AddCollider_Injected(UnityEngine.ParticleSystem/"
    "TriggerModule&,System.IntPtr)",
    void, trigger_add_collider, (ModuleRef* m, intptr_t col)) {
    if (ParticleSystem* ps = for_write(m)) {
        Object* o = object_from_ptr(col);
        ps->edit().trigger.ensure().collider_ids.push_back((o && !o->is_destroyed()) ? o->instance_id : 0);
    }
}
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/TriggerModule::AddCollider_Injected(UnityEngine.ParticleSystem/"
    "TriggerModule&,UnityEngine.Component)",
    void, trigger_add_collider_2020, (ModuleRef* m, Il2CppObject* col)) {
    trigger_add_collider(m, managed::cached_ptr(col));
}
RADICAL_ICALL("UnityEngine.ParticleSystem/TriggerModule::AddCollider(UnityEngine.Component)", void,
              trigger_add_collider_direct, (ModuleRef* m, Il2CppObject* col)) {
    trigger_add_collider(m, managed::cached_ptr(col));
}
RADICAL_ICALL("UnityEngine.ParticleSystem/TriggerModule::RemoveCollider(System.Int32)", void, trigger_remove_collider,
              (ModuleRef* m, int32_t index)) {
    if (ParticleSystem* ps = for_write(m)) {
        auto& ids = ps->edit().trigger.ensure().collider_ids;
        if (index >= 0 && size_t(index) < ids.size()) ids.erase(ids.begin() + index);
    }
}
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/TriggerModule::RemoveCollider_Injected(UnityEngine.ParticleSystem/"
    "TriggerModule&,System.Int32)",
    void, trigger_remove_collider_injected, (ModuleRef* m, int32_t index)) {
    trigger_remove_collider(m, index);
}
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/TriggerModule::RemoveColliderObject_Injected(UnityEngine.ParticleSystem/"
    "TriggerModule&,System.IntPtr)",
    void, trigger_remove_collider_object, (ModuleRef* m, intptr_t col)) {
    if (ParticleSystem* ps = for_write(m); ps && ps->cfg().trigger) {
        Object* o = object_from_ptr(col);
        if (!o) return;
        auto& ids = ps->edit().trigger.ensure().collider_ids;
        ids.erase(std::remove(ids.begin(), ids.end(), o->instance_id), ids.end());
    }
}
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/TriggerModule::RemoveColliderObject_Injected(UnityEngine.ParticleSystem/"
    "TriggerModule&,UnityEngine.Component)",
    void, trigger_remove_collider_object_2020, (ModuleRef* m, Il2CppObject* col)) {
    trigger_remove_collider_object(m, managed::cached_ptr(col));
}
RADICAL_ICALL("UnityEngine.ParticleSystem/TriggerModule::RemoveCollider(UnityEngine.Component)", void,
              trigger_remove_collider_object_direct, (ModuleRef* m, Il2CppObject* col)) {
    trigger_remove_collider_object(m, managed::cached_ptr(col));
}
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/TriggerModule::SetCollider_Injected(UnityEngine.ParticleSystem/"
    "TriggerModule&,System.Int32,System.IntPtr)",
    void, trigger_set_collider, (ModuleRef* m, int32_t index, intptr_t col)) {
    constexpr int32_t kMaxColliderIndex = 1024;
    if (ParticleSystem* ps = for_write(m); ps && index >= 0 && index <= kMaxColliderIndex) {
        auto& ids = ps->edit().trigger.ensure().collider_ids;
        if (size_t(index) >= ids.size()) ids.resize(size_t(index) + 1, 0);
        Object* o = object_from_ptr(col);
        ids[size_t(index)] = (o && !o->is_destroyed()) ? o->instance_id : 0;
    }
}
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/TriggerModule::SetCollider_Injected(UnityEngine.ParticleSystem/"
    "TriggerModule&,System.Int32,UnityEngine.Component)",
    void, trigger_set_collider_2020, (ModuleRef* m, int32_t index, Il2CppObject* col)) {
    trigger_set_collider(m, index, managed::cached_ptr(col));
}
RADICAL_ICALL("UnityEngine.ParticleSystem/TriggerModule::SetCollider(System.Int32,UnityEngine.Component)", void,
              trigger_set_collider_direct, (ModuleRef* m, int32_t index, Il2CppObject* col)) {
    trigger_set_collider(m, index, managed::cached_ptr(col));
}
RADICAL_ICALL(
    "UnityEngine.ParticleSystem/TriggerModule::GetCollider_Injected(UnityEngine.ParticleSystem/"
    "TriggerModule&,System.Int32)",
    intptr_t, trigger_get_collider, (ModuleRef* m, int32_t index)) {
    static const bool direct = module_getter_returns_wrapper("TriggerModule", "GetCollider_Injected", 2);
    ParticleSystem* ps = sys(m);
    if (!ps || !ps->cfg().trigger) return 0;
    const auto& ids = ps->cfg().trigger.raw()->collider_ids;
    if (index < 0 || size_t(index) >= ids.size()) return 0;
    return return_module_object(find_object(ids[size_t(index)]), direct);
}
RADICAL_ICALL("UnityEngine.ParticleSystem/TriggerModule::GetCollider(System.Int32)", Il2CppObject*,
              trigger_get_collider_direct, (ModuleRef* m, int32_t index)) {
    ParticleSystem* ps = sys(m);
    if (!ps || !ps->cfg().trigger) return nullptr;
    const auto& ids = ps->cfg().trigger.raw()->collider_ids;
    if (index < 0 || size_t(index) >= ids.size()) return nullptr;
    return managed::wrapper_of(find_object(ids[size_t(index)]));
}

// ParticleSystemExtensionsImpl: Collision events and Trigger particles.
namespace {

void collect_collision_events(const ParticleSystem* ps, const GameObject* go,
                              std::vector<ManagedParticleCollisionEvent>& out) {
    out.clear();
    if (!ps || !go || !ps->physics_state) return;
    const int32_t go_id = go->instance_id;
    for (const ParticleCollisionEvent& ev : ps->physics_state->collision_events) {
        if (ev.target_go_id != go_id && ev.collider_go_id != go_id) continue;
        ManagedParticleCollisionEvent m{};
        m.intersection = ev.intersection;
        m.normal = ev.normal;
        m.velocity = ev.velocity;
        m.collider_instance_id = ev.collider_instance_id;
        out.push_back(m);
    }
}

void collect_trigger_particles(const ParticleSystem* ps, int32_t type, std::vector<ManagedParticle>& out) {
    out.clear();
    if (!ps || !ps->physics_state || type < 0 || type >= 4) return;
    const auto& entries = ps->physics_state->trigger_events[type];
    out.reserve(entries.size());
    for (const TriggerParticleEntry& e : entries) {
        ManagedParticle m{};
        particle_to_managed(e.particle, m);
        out.push_back(m);
    }
}

void apply_trigger_particles(ParticleSystem* ps, int32_t type, const ManagedParticle* data, size_t data_count,
                             int32_t offset, int32_t count) {
    if (!ps || !ps->physics_state || !data || type < 0 || type >= 4 || offset < 0 || count <= 0) return;
    auto& entries = ps->physics_state->trigger_events[type];
    const size_t avail = std::min(entries.size(), data_count);
    if (size_t(offset) >= avail) return;
    const size_t n = std::min(size_t(count), avail - size_t(offset));
    bool any_dead = false;
    bool any_changed = false;
    for (size_t k = 0; k < n; ++k) {
        const size_t slot = size_t(offset) + k;
        TriggerParticleEntry& entry = entries[slot];
        if (entry.live_index == ParticlePhysicsState::kInvalidTriggerLiveIndex) continue;
        Particle updated = particle_from_managed(data[slot]);
        size_t live = ps->particles.size();
        if (entry.live_index < ps->particles.size() && ps->particles[entry.live_index].seed == entry.particle.seed) {
            live = entry.live_index;
        } else if (entry.particle.seed != 0) {
            for (size_t j = 0; j < ps->particles.size(); ++j) {
                if (ps->particles[j].seed == entry.particle.seed) {
                    live = j;
                    break;
                }
            }
        }
        if (live < ps->particles.size()) {
            updated.trigger_inside = ps->particles[live].trigger_inside;
            ps->particles[live] = updated;
            entry.particle = updated;
            entry.live_index = uint32_t(live);
            any_changed = true;
            if (!(updated.lifetime > 0.0f)) any_dead = true;
        }
    }
    if (any_dead) {
        auto& v = ps->particles;
        for (size_t i = 0; i < v.size();) {
            if (!(v[i].lifetime > 0.0f)) {
                ps->physics_state->on_particle_swap_remove(uint32_t(i), uint32_t(v.size() - 1));
                v[i] = v.back();
                v.pop_back();
            } else {
                ++i;
            }
        }
    }
    if (any_changed) particles::sync_nonempty(ps);
}

}  // namespace

// ParticleCollisionEvent.colliderComponent (Unity 6000.3 EntityId&, Unity 6000.0 Int32, Unity 2020 direct).
RADICAL_ICALL("UnityEngine.ParticleCollisionEvent::InstanceIDToColliderComponent_Injected(UnityEngine.EntityId&)",
              intptr_t, particle_collision_event_to_collider_6000_3, (int32_t* entity_id)) {
    if (!entity_id || *entity_id == 0) return 0;
    return managed::return_object(find_object(*entity_id));
}
RADICAL_ICALL("UnityEngine.ParticleCollisionEvent::InstanceIDToColliderComponent_Injected(System.Int32)", intptr_t,
              particle_collision_event_to_collider_6000_0, (int32_t instance_id)) {
    return instance_id ? managed::return_object(find_object(instance_id)) : 0;
}
RADICAL_ICALL("UnityEngine.ParticleCollisionEvent::InstanceIDToColliderComponent(System.Int32)", Il2CppObject*,
              particle_collision_event_to_collider_2020, (int32_t instance_id)) {
    return instance_id ? managed::wrapper_of(find_object(instance_id)) : nullptr;
}

RADICAL_ICALL("UnityEngine.ParticleSystemExtensionsImpl::GetSafeCollisionEventSize_Injected(System.IntPtr)", int32_t,
              ps_ext_get_safe_collision_event_size_injected, (intptr_t ps_ptr)) {
    ParticleSystem* ps = sys(ps_ptr);
    return (ps && ps->physics_state) ? int32_t(ps->physics_state->collision_events.size()) : 0;
}

RADICAL_ICALL("UnityEngine.ParticleSystemExtensionsImpl::GetSafeCollisionEventSize(UnityEngine.ParticleSystem)",
              int32_t, ps_ext_get_safe_collision_event_size, (Il2CppObject* ps_obj)) {
    return ps_ext_get_safe_collision_event_size_injected(managed::cached_ptr(ps_obj));
}

RADICAL_ICALL(
    "UnityEngine.ParticleSystemExtensionsImpl::GetCollisionEvents(UnityEngine.ParticleSystem,UnityEngine.GameObject,"
    "System.Collections.Generic.List_UnityEngine_ParticleCollisionEvent)",
    int32_t, ps_ext_get_collision_events, (Il2CppObject* ps_obj, Il2CppObject* go_obj, Il2CppObject* list)) {
    if (!list) return 0;
    std::vector<ManagedParticleCollisionEvent> out;
    collect_collision_events(sys(managed::cached_ptr(ps_obj)), object_cast<GameObject>(managed::cached_ptr(go_obj)),
                             out);
    bindings::fill_list<ManagedParticleCollisionEvent>(list, out.data(), out.size(),
                                                       "ParticlePhysicsExtensions.GetCollisionEvents");
    return int32_t(out.size());
}

RADICAL_ICALL(
    "UnityEngine.ParticleSystemExtensionsImpl::GetCollisionEvents_Injected(System.IntPtr,System.IntPtr,"
    "UnityEngine.Bindings.BlittableListWrapper&)",
    int32_t, ps_ext_get_collision_events_injected,
    (intptr_t ps_ptr, intptr_t go_ptr, bindings::BlittableListWrapper* list)) {
    std::vector<ManagedParticleCollisionEvent> out;
    collect_collision_events(sys(ps_ptr), object_cast<GameObject>(go_ptr), out);
    return bindings::fill_blittable_list(list, out);
}

RADICAL_ICALL(
    "UnityEngine.ParticleSystemExtensionsImpl::GetCollisionEventsDeprecated_Injected(System.IntPtr,System.IntPtr,"
    "UnityEngine.Bindings.BlittableArrayWrapper&)",
    int32_t, ps_ext_get_collision_events_deprecated_injected,
    (intptr_t ps_ptr, intptr_t go_ptr, BlittableArrayWrapper* arr)) {
    if (!arr || !arr->data || arr->size <= 0) return 0;
    std::vector<ManagedParticleCollisionEvent> out;
    collect_collision_events(sys(ps_ptr), object_cast<GameObject>(go_ptr), out);
    const int32_t n = std::min<int32_t>(arr->size, int32_t(out.size()));
    if (n > 0) std::memcpy(arr->data, out.data(), size_t(n) * sizeof(ManagedParticleCollisionEvent));
    return n;
}

RADICAL_ICALL(
    "UnityEngine.ParticleSystemExtensionsImpl::GetCollisionEventsDeprecated(UnityEngine.ParticleSystem,"
    "UnityEngine.GameObject,UnityEngine.ParticleCollisionEvent[])",
    int32_t, ps_ext_get_collision_events_deprecated,
    (Il2CppObject* ps_obj, Il2CppObject* go_obj, Il2CppArray* arr)) {
    auto view = particle_array(arr);
    return ps_ext_get_collision_events_deprecated_injected(managed::cached_ptr(ps_obj), managed::cached_ptr(go_obj),
                                                           &view);
}

RADICAL_ICALL(
    "UnityEngine.ParticleSystemExtensionsImpl::GetSafeTriggerParticlesSize_Injected(System.IntPtr,System.Int32)",
    int32_t, ps_ext_get_safe_trigger_particles_size_injected, (intptr_t ps_ptr, int32_t type)) {
    ParticleSystem* ps = sys(ps_ptr);
    if (!ps || !ps->physics_state || type < 0 || type >= 4) return 0;
    return int32_t(ps->physics_state->trigger_events[type].size());
}

RADICAL_ICALL(
    "UnityEngine.ParticleSystemExtensionsImpl::GetSafeTriggerParticlesSize(UnityEngine.ParticleSystem,System.Int32)",
    int32_t, ps_ext_get_safe_trigger_particles_size, (Il2CppObject* ps_obj, int32_t type)) {
    return ps_ext_get_safe_trigger_particles_size_injected(managed::cached_ptr(ps_obj), type);
}

RADICAL_ICALL(
    "UnityEngine.ParticleSystemExtensionsImpl::GetTriggerParticles_Injected(System.IntPtr,System.Int32,System.Object)",
    int32_t, ps_ext_get_trigger_particles_obj_injected, (intptr_t ps_ptr, int32_t type, Il2CppObject* list)) {
    if (!list) return 0;
    std::vector<ManagedParticle> out;
    collect_trigger_particles(sys(ps_ptr), type, out);
    bindings::fill_list<ManagedParticle>(list, out.data(), out.size(), "ParticlePhysicsExtensions.GetTriggerParticles");
    return int32_t(out.size());
}

RADICAL_ICALL(
    "UnityEngine.ParticleSystemExtensionsImpl::GetTriggerParticles_Injected(System.IntPtr,System.Int32,"
    "UnityEngine.Bindings.BlittableListWrapper&)",
    int32_t, ps_ext_get_trigger_particles_blittable_injected,
    (intptr_t ps_ptr, int32_t type, bindings::BlittableListWrapper* list)) {
    std::vector<ManagedParticle> out;
    collect_trigger_particles(sys(ps_ptr), type, out);
    return bindings::fill_blittable_list(list, out);
}

RADICAL_ICALL(
    "UnityEngine.ParticleSystemExtensionsImpl::GetTriggerParticles(UnityEngine.ParticleSystem,System.Int32,"
    "System.Object)",
    int32_t, ps_ext_get_trigger_particles_obj, (Il2CppObject* ps_obj, int32_t type, Il2CppObject* list)) {
    return ps_ext_get_trigger_particles_obj_injected(managed::cached_ptr(ps_obj), type, list);
}

RADICAL_ICALL(
    "UnityEngine.ParticleSystemExtensionsImpl::GetTriggerParticles(UnityEngine.ParticleSystem,System.Int32,"
    "System.Collections.Generic.List_UnityEngine_ParticleSystem_Particle)",
    int32_t, ps_ext_get_trigger_particles_list, (Il2CppObject* ps_obj, int32_t type, Il2CppObject* list)) {
    return ps_ext_get_trigger_particles_obj_injected(managed::cached_ptr(ps_obj), type, list);
}

RADICAL_ICALL(
    "UnityEngine.ParticleSystemExtensionsImpl::SetTriggerParticles_Injected(System.IntPtr,System.Int32,System.Object,"
    "System.Int32,System.Int32)",
    void, ps_ext_set_trigger_particles_obj_injected,
    (intptr_t ps_ptr, int32_t type, Il2CppObject* list, int32_t offset, int32_t count)) {
    size_t n = 0;
    const ManagedParticle* data =
        bindings::read_list<ManagedParticle>(list, n, "ParticlePhysicsExtensions.SetTriggerParticles");
    apply_trigger_particles(for_write(ps_ptr), type, data, n, offset, count);
}

RADICAL_ICALL(
    "UnityEngine.ParticleSystemExtensionsImpl::SetTriggerParticles_Injected(System.IntPtr,System.Int32,"
    "UnityEngine.Bindings.BlittableListWrapper&,System.Int32,System.Int32)",
    void, ps_ext_set_trigger_particles_blittable_injected,
    (intptr_t ps_ptr, int32_t type, bindings::BlittableListWrapper* list, int32_t offset, int32_t count)) {
    if (!list || !list->array.data || list->list_size <= 0) return;
    apply_trigger_particles(for_write(ps_ptr), type, static_cast<const ManagedParticle*>(list->array.data),
                            size_t(list->list_size), offset, count);
}

RADICAL_ICALL(
    "UnityEngine.ParticleSystemExtensionsImpl::SetTriggerParticles(UnityEngine.ParticleSystem,System.Int32,"
    "System.Object,System.Int32,System.Int32)",
    void, ps_ext_set_trigger_particles_obj,
    (Il2CppObject* ps_obj, int32_t type, Il2CppObject* list, int32_t offset, int32_t count)) {
    ps_ext_set_trigger_particles_obj_injected(managed::cached_ptr(ps_obj), type, list, offset, count);
}

RADICAL_ICALL(
    "UnityEngine.ParticleSystemExtensionsImpl::SetTriggerParticles(UnityEngine.ParticleSystem,System.Int32,"
    "System.Collections.Generic.List_UnityEngine_ParticleSystem_Particle,System.Int32,System.Int32)",
    void, ps_ext_set_trigger_particles_list,
    (Il2CppObject* ps_obj, int32_t type, Il2CppObject* list, int32_t offset, int32_t count)) {
    ps_ext_set_trigger_particles_obj_injected(managed::cached_ptr(ps_obj), type, list, offset, count);
}

// --- ParticleSystemRenderer -----------------------------------------------------------------------------------------

#define PSR_PROP(prop, type, arg, field)                                                                           \
    RADICAL_ICALL("UnityEngine.ParticleSystemRenderer::get_" #prop "_Injected(System.IntPtr)", type,              \
                  psr_get_##prop, (intptr_t self)) {                                                              \
        auto* r = object_cast<ParticleSystemRenderer>(self);                                                      \
        return r ? r->field : type{};                                                                             \
    }                                                                                                             \
    RADICAL_ICALL("UnityEngine.ParticleSystemRenderer::set_" #prop "_Injected(System.IntPtr," arg ")", void,      \
                  psr_set_##prop, (intptr_t self, type v)) {                                                      \
        if (auto* r = object_cast<ParticleSystemRenderer>(self)) r->field = v;                                    \
    }

PSR_PROP(renderMode, int32_t, "UnityEngine.ParticleSystemRenderMode", render_mode)
PSR_PROP(sortMode, int32_t, "UnityEngine.ParticleSystemSortMode", sort_mode)
PSR_PROP(alignment, int32_t, "UnityEngine.ParticleSystemRenderSpace", render_alignment)
PSR_PROP(lengthScale, float, "System.Single", length_scale)
PSR_PROP(velocityScale, float, "System.Single", velocity_scale)
PSR_PROP(cameraVelocityScale, float, "System.Single", camera_velocity_scale)
PSR_PROP(normalDirection, float, "System.Single", normal_direction)
PSR_PROP(shadowBias, float, "System.Single", shadow_bias)
PSR_PROP(sortingFudge, float, "System.Single", sorting_fudge)
PSR_PROP(minParticleSize, float, "System.Single", min_particle_size)
PSR_PROP(maxParticleSize, float, "System.Single", max_particle_size)
PSR_PROP(enableGPUInstancing, bool, "System.Boolean", enable_gpu_instancing)
PSR_PROP(allowRoll, bool, "System.Boolean", allow_roll)
PSR_PROP(freeformStretching, bool, "System.Boolean", freeform_stretching)
PSR_PROP(rotateWithStretchDirection, bool, "System.Boolean", rotate_with_stretch_direction)
PSR_PROP(applyActiveColorSpace, bool, "System.Boolean", apply_active_color_space)

#undef PSR_PROP

RADICAL_DIRECT_GET("UnityEngine.ParticleSystemRenderer::get_velocityScale()", float, psr_get_velocity_scale_direct,
                   psr_get_velocityScale)
RADICAL_DIRECT_SET("UnityEngine.ParticleSystemRenderer::set_velocityScale(System.Single)",
                   psr_set_velocity_scale_direct, psr_set_velocityScale, float)

RADICAL_ICALL("UnityEngine.ParticleSystemRenderer::get_maskInteraction_Injected(System.IntPtr)", int32_t,
              psr_get_maskInteraction, (intptr_t self)) {
    auto* r = object_cast<ParticleSystemRenderer>(self);
    return r ? r->mask_interaction : 0;
}
RADICAL_ICALL(
    "UnityEngine.ParticleSystemRenderer::set_maskInteraction_Injected(System.IntPtr,UnityEngine.SpriteMaskInteraction)",
    void, psr_set_maskInteraction, (intptr_t self, int32_t v)) {
    if (auto* r = object_cast<ParticleSystemRenderer>(self)) {
        if (r->mask_interaction != v) {
            r->mask_interaction = v;
            note_anim_target_write(r, AnimWriteDomain::RenderProp);
        }
    }
}

RADICAL_ICALL("UnityEngine.ParticleSystemRenderer::get_pivot_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              psr_get_pivot, (intptr_t self, Vector3* out)) {
    auto* r = object_cast<ParticleSystemRenderer>(self);
    if (out) *out = r ? r->pivot : Vector3{0, 0, 0};
}
RADICAL_ICALL("UnityEngine.ParticleSystemRenderer::set_pivot_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              psr_set_pivot, (intptr_t self, Vector3* in)) {
    if (auto* r = object_cast<ParticleSystemRenderer>(self); r && in) r->pivot = *in;
}
RADICAL_ICALL("UnityEngine.ParticleSystemRenderer::get_flip_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              psr_get_flip, (intptr_t self, Vector3* out)) {
    auto* r = object_cast<ParticleSystemRenderer>(self);
    if (out) *out = r ? r->flip : Vector3{0, 0, 0};
}
RADICAL_ICALL("UnityEngine.ParticleSystemRenderer::set_flip_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              psr_set_flip, (intptr_t self, Vector3* in)) {
    if (auto* r = object_cast<ParticleSystemRenderer>(self); r && in) r->flip = *in;
}
// Trails and meshes are not drawn: no trail material, no mesh.
RADICAL_ICALL("UnityEngine.ParticleSystemRenderer::get_trailMaterial_Injected(System.IntPtr)", intptr_t,
              psr_get_trail_material, (intptr_t self)) {
    return 0;
}
// BakeMesh includes billboard and mesh particles even when the renderer is disabled (particles/particles.h).
RADICAL_ICALL("UnityEngine.ParticleSystemRenderer::BakeMesh_Injected(System.IntPtr,System.IntPtr,System.IntPtr,UnityEngine.ParticleSystemBakeMeshOptions)",
              void, psr_bake_mesh, (intptr_t self, intptr_t mesh, intptr_t camera, int32_t options)) {
    bake_mesh(object_cast<ParticleSystemRenderer>(self), object_cast<Camera>(camera), options,
              object_cast<render::Mesh>(mesh));
}
// BakeTrailsMesh: trails aren't simulated, so an empty mesh (flush pending catchup first for consistency).
RADICAL_ICALL("UnityEngine.ParticleSystemRenderer::BakeTrailsMesh_Injected(System.IntPtr,System.IntPtr,System.IntPtr,UnityEngine.ParticleSystemBakeMeshOptions)",
              void, psr_bake_trails_mesh, (intptr_t self, intptr_t mesh, intptr_t camera, int32_t options)) {
    if (auto* r = object_cast<ParticleSystemRenderer>(self)) {
        if (ParticleSystem* ps = system_of(r); ps && ps->culled_elapsed_time > 0.0f) flush_culled_catchup(ps);
    }
    if (auto* m = object_cast<render::Mesh>(mesh)) m->clear(false);
}
RADICAL_ICALL("UnityEngine.ParticleSystemRenderer::get_mesh_Injected(System.IntPtr)", intptr_t, psr_get_mesh,
              (intptr_t self)) {
    auto* r = object_cast<ParticleSystemRenderer>(self);
    return r ? managed::return_object(find_object(r->mesh_id)) : 0;
}
RADICAL_ICALL("UnityEngine.ParticleSystemRenderer::set_mesh_Injected(System.IntPtr,System.IntPtr)", void,
              psr_set_mesh, (intptr_t self, intptr_t mesh)) {
    auto* r = object_cast<ParticleSystemRenderer>(self);
    Object* o = object_from_ptr(mesh);
    if (r) r->mesh_id = o ? o->instance_id : 0;
}

}  // namespace radical
