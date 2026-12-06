// ParticleSystem and ParticleSystemRenderer from serialized data (scenes and prefabs), and their copies for
// AddComponent and Instantiate. Read with the generic walker: a ParticleSystem has some 2,000 serialized fields, of
// which the modules below are kept; renamed or missing fields keep Unity's defaults.
#include <cstring>

#include "assets/assets.h"
#include "core/log.h"
#include "particles/particles.h"
#include "player/player.h"
#include "serialize/asset_db.h"
#include "serialize/value.h"

namespace radical::particles {

namespace {

namespace ser = serialize;

// --- Value readers ----------------------------------------------------------------------------------------------

struct Reader {
    const ser::TypeTree& tree;
    ser::ObjectHandle h;

    const ser::Value* at(const ser::Value* v, const char* name) const { return v ? v->field(tree, name) : nullptr; }

    static double num(const ser::Value* v, double def) {
        if (!v) return def;
        switch (v->kind) {
            case ser::Value::Kind::Bool: return v->b ? 1 : 0;
            case ser::Value::Kind::Int: return double(v->i);
            case ser::Value::Kind::UInt: return double(v->u);
            case ser::Value::Kind::Float: return v->f;
            default: return def;
        }
    }
    float f32(const ser::Value* v, const char* name, float def) const { return float(num(at(v, name), def)); }
    int32_t i32(const ser::Value* v, const char* name, int32_t def) const { return int32_t(num(at(v, name), def)); }
    uint32_t u32(const ser::Value* v, const char* name, uint32_t def) const {
        return uint32_t(int64_t(num(at(v, name), def)));
    }
    bool flag(const ser::Value* v, const char* name, bool def) const { return num(at(v, name), def ? 1 : 0) != 0; }

    Vector2 vec2(const ser::Value* v, const char* name, Vector2 def) const {
        const ser::Value* o = at(v, name);
        if (!o) return def;
        return {f32(o, "x", def.x), f32(o, "y", def.y)};
    }
    Vector3 vec3(const ser::Value* v, const char* name, Vector3 def) const {
        const ser::Value* o = at(v, name);
        if (!o) return def;
        return {f32(o, "x", def.x), f32(o, "y", def.y), f32(o, "z", def.z)};
    }
    Color color(const ser::Value* o, Color def) const {
        if (!o) return def;
        if (const ser::Value* packed = at(o, "rgba")) {  // ColorRGBA as one uint (older versions)
            const uint32_t c = uint32_t(num(packed, 0));
            return {float(c & 255) / 255.0f, float((c >> 8) & 255) / 255.0f, float((c >> 16) & 255) / 255.0f,
                    float(c >> 24) / 255.0f};
        }
        return {f32(o, "r", def.r), f32(o, "g", def.g), f32(o, "b", def.b), f32(o, "a", def.a)};
    }
    // A PPtr's object, loaded (instance id), 0 for none.
    int32_t object_id(const ser::Value* v, const char* name) const {
        const ser::Value* p = name ? at(v, name) : v;
        if (!p) return 0;
        ser::unity::PPtr ptr;
        ptr.file_id = i32(p, "m_FileID", 0);
        ptr.path_id = int64_t(num(at(p, "m_PathID"), 0));
        if (ptr.null()) return 0;
        Object* o = assets::load(h.file, ptr);
        return o ? o->instance_id : 0;
    }

    void curve(const ser::Value* v, Curve& out) const {
        const ser::Value* keys = at(v, "m_Curve");
        if (!keys || keys->kind != ser::Value::Kind::Array) return;
        std::vector<NativeKeyframe> k;
        k.reserve(keys->items.size());
        for (const ser::Value& kv : keys->items) {
            NativeKeyframe kf;
            kf.time = f32(&kv, "time", 0);
            kf.value = f32(&kv, "value", 0);
            kf.in_tangent = f32(&kv, "inSlope", 0);
            kf.out_tangent = f32(&kv, "outSlope", 0);
            kf.weighted_mode = i32(&kv, "weightedMode", 0);
            kf.in_weight = f32(&kv, "inWeight", 1.0f / 3);
            kf.out_weight = f32(&kv, "outWeight", 1.0f / 3);
            k.push_back(kf);
        }
        out.set_keys(std::move(k));
    }
    void min_max(const ser::Value* parent, const char* name, MinMaxCurve& out) const {
        const ser::Value* v = at(parent, name);
        if (!v) return;
        out.mode = uint8_t(i32(v, "minMaxState", out.mode));
        out.scalar = f32(v, "scalar", out.scalar);
        out.min_scalar = f32(v, "minScalar", out.min_scalar);
        if (out.mode == kCurve || out.mode == kTwoCurves) {
            curve(at(v, "maxCurve"), out.edit_max_curve());
            if (out.mode == kTwoCurves) curve(at(v, "minCurve"), out.edit_min_curve());
        } else {
            out.curves.reset();
        }
    }
    void gradient(const ser::Value* v, Gradient& g) const {
        if (!v) return;
        g.mode = uint8_t(i32(v, "m_Mode", 0));
        g.color_count = uint8_t(std::min(8, std::max(1, i32(v, "m_NumColorKeys", 2))));
        g.alpha_count = uint8_t(std::min(8, std::max(1, i32(v, "m_NumAlphaKeys", 2))));
        char name[16];
        for (int i = 0; i < 8; i++) {
            std::snprintf(name, sizeof name, "key%d", i);
            const Color c = color(at(v, name), {0, 0, 0, 0});
            g.colors[i] = {c.r, c.g, c.b, 1};
            g.alphas[i] = c.a;
            std::snprintf(name, sizeof name, "ctime%d", i);
            g.color_times[i] = float(num(at(v, name), 0)) / 65535.0f;
            std::snprintf(name, sizeof name, "atime%d", i);
            g.alpha_times[i] = float(num(at(v, name), 0)) / 65535.0f;
        }
    }
    void min_max_gradient(const ser::Value* parent, const char* name, MinMaxGradient& out) const {
        const ser::Value* v = at(parent, name);
        if (!v) return;
        out.mode = uint8_t(i32(v, "minMaxState", out.mode));
        out.min_color = color(at(v, "minColor"), out.min_color);
        out.max_color = color(at(v, "maxColor"), out.max_color);
        if (out.mode == kGradient || out.mode == kTwoGradients || out.mode == kRandomColor) {
            gradient(at(v, "maxGradient"), out.edit_max_gradient());
            if (out.mode == kTwoGradients) gradient(at(v, "minGradient"), out.edit_min_gradient());
        } else {
            out.gradients.reset();
        }
    }
    void multi_mode(const ser::Value* parent, const char* name, MultiModeValue& out) const {
        const ser::Value* v = at(parent, name);
        if (!v) return;
        if (v->kind != ser::Value::Kind::Object) {  // a plain float before Unity 2017
            out.value = float(num(v, out.value));
            return;
        }
        out.value = f32(v, "value", out.value);
        out.mode = i32(v, "mode", 0);
        out.spread = f32(v, "spread", 0);
        min_max(v, "speed", out.speed);
    }
};

void read_config(const Reader& r, const ser::Value& v, SystemConfig& c) {
    const ser::Value* root = &v;
    MainModule& m = c.main;
    m.duration = r.f32(root, "lengthInSec", m.duration);
    m.simulation_speed = r.f32(root, "simulationSpeed", 1);
    m.stop_action = r.i32(root, "stopAction", 0);
    m.culling_mode = r.i32(root, "cullingMode", 0);
    m.emitter_velocity_mode = r.i32(root, "emitterVelocityMode", 1);
    m.looping = r.flag(root, "looping", true);
    m.prewarm = r.flag(root, "prewarm", false);
    m.play_on_awake = r.flag(root, "playOnAwake", true);
    m.use_unscaled_time = r.flag(root, "useUnscaledTime", false);
    m.auto_random_seed = r.flag(root, "autoRandomSeed", true);
    r.min_max(root, "startDelay", m.start_delay);
    m.simulation_space = r.i32(root, "moveWithTransform", 0);
    m.custom_space_id = r.object_id(root, "moveWithCustomTransform");
    m.scaling_mode = r.i32(root, "scalingMode", 1);
    m.random_seed = uint32_t(r.i32(root, "randomSeed", 0));

    const ser::Value* init = r.at(root, "InitialModule");
    r.min_max(init, "startLifetime", m.start_lifetime);
    r.min_max(init, "startSpeed", m.start_speed);
    r.min_max_gradient(init, "startColor", m.start_color);
    r.min_max(init, "startSize", m.start_size);
    r.min_max(init, "startSizeY", m.start_size_y);
    r.min_max(init, "startSizeZ", m.start_size_z);
    r.min_max(init, "startRotationX", m.start_rotation_x);
    r.min_max(init, "startRotationY", m.start_rotation_y);
    r.min_max(init, "startRotation", m.start_rotation);
    m.flip_rotation = r.f32(init, "randomizeRotationDirection", 0);
    m.max_particles = std::max(0, r.i32(init, "maxNumParticles", 1000));
    m.custom_emitter_velocity = r.vec3(init, "customEmitterVelocity", {0, 0, 0});
    m.size3d = r.flag(init, "size3D", false);
    m.rotation3d = r.flag(init, "rotation3D", false);
    r.min_max(init, "gravityModifier", m.gravity_modifier);

    const ser::Value* em = r.at(root, "EmissionModule");
    c.emission.enabled = r.flag(em, "enabled", true);
    r.min_max(em, "rateOverTime", c.emission.rate_over_time);
    r.min_max(em, "rateOverDistance", c.emission.rate_over_distance);
    if (const ser::Value* bursts = r.at(em, "m_Bursts"); bursts && bursts->kind == ser::Value::Kind::Array) {
        const int32_t count = std::min<int32_t>(r.i32(em, "m_BurstCount", int32_t(bursts->items.size())),
                                                int32_t(bursts->items.size()));
        for (int32_t i = 0; i < count; i++) {
            const ser::Value& b = bursts->items[size_t(i)];
            Burst bu;
            bu.time = r.f32(&b, "time", 0);
            r.min_max(&b, "countCurve", bu.count);
            bu.cycles = r.i32(&b, "cycleCount", 1);
            bu.interval = r.f32(&b, "repeatInterval", 0.01f);
            bu.probability = r.f32(&b, "probability", 1);
            c.emission.bursts.push_back(bu);
        }
    }

    const ser::Value* sh = r.at(root, "ShapeModule");
    ShapeModule& s = c.shape;
    s.enabled = r.flag(sh, "enabled", true);
    s.type = r.i32(sh, "type", kCone);
    s.angle = r.f32(sh, "angle", 25);
    s.length = r.f32(sh, "length", 5);
    s.box_thickness = r.vec3(sh, "boxThickness", {0, 0, 0});
    s.radius_thickness = r.f32(sh, "radiusThickness", 1);
    s.donut_radius = r.f32(sh, "donutRadius", 0.2f);
    s.position = r.vec3(sh, "m_Position", {0, 0, 0});
    s.rotation = r.vec3(sh, "m_Rotation", {0, 0, 0});
    s.scale = r.vec3(sh, "m_Scale", {1, 1, 1});
    s.radius.value = 1;
    r.multi_mode(sh, "radius", s.radius);
    s.arc.value = 360;
    r.multi_mode(sh, "arc", s.arc);
    s.random_direction = r.f32(sh, "randomDirectionAmount", 0);
    s.spherical_direction = r.f32(sh, "sphericalDirectionAmount", 0);
    s.random_position = r.f32(sh, "randomPositionAmount", 0);
    s.align_to_direction = r.flag(sh, "alignToDirection", false);
    if (s.enabled && (s.type == kSprite || s.type == kSpriteRenderer)) {
        s.sprite_id = r.object_id(sh, "m_Sprite");
        s.sprite_renderer_id = r.object_id(sh, "m_SpriteRenderer");
    }

    const ser::Value* vel = r.at(root, "VelocityModule");
    if (r.flag(vel, "enabled", false)) {
        VelocityModule& vm = c.velocity.ensure();
        vm.enabled = true;
        r.min_max(vel, "x", vm.x);
        r.min_max(vel, "y", vm.y);
        r.min_max(vel, "z", vm.z);
        r.min_max(vel, "orbitalX", vm.orbital_x);
        r.min_max(vel, "orbitalY", vm.orbital_y);
        r.min_max(vel, "orbitalZ", vm.orbital_z);
        r.min_max(vel, "orbitalOffsetX", vm.offset_x);
        r.min_max(vel, "orbitalOffsetY", vm.offset_y);
        r.min_max(vel, "orbitalOffsetZ", vm.offset_z);
        r.min_max(vel, "radial", vm.radial);
        r.min_max(vel, "speedModifier", vm.speed_modifier);
        vm.world_space = r.flag(vel, "inWorldSpace", false);
    }

    const ser::Value* lim = r.at(root, "ClampVelocityModule");
    if (r.flag(lim, "enabled", false)) {
        LimitVelocityModule& lm = c.limit_velocity.ensure();
        lm.enabled = true;
        r.min_max(lim, "x", lm.x);
        r.min_max(lim, "y", lm.y);
        r.min_max(lim, "z", lm.z);
        r.min_max(lim, "magnitude", lm.magnitude);
        r.min_max(lim, "drag", lm.drag);
        lm.separate_axes = r.flag(lim, "separateAxis", false);
        lm.world_space = r.flag(lim, "inWorldSpace", false);
        lm.dampen = r.f32(lim, "dampen", 0);
        lm.multiply_drag_by_size = r.flag(lim, "multiplyDragByParticleSize", true);
        lm.multiply_drag_by_velocity = r.flag(lim, "multiplyDragByParticleVelocity", true);
    }

    const ser::Value* fo = r.at(root, "ForceModule");
    if (r.flag(fo, "enabled", false)) {
        ForceModule& fm = c.force.ensure();
        fm.enabled = true;
        r.min_max(fo, "x", fm.x);
        r.min_max(fo, "y", fm.y);
        r.min_max(fo, "z", fm.z);
        fm.world_space = r.flag(fo, "inWorldSpace", false);
        fm.randomize_per_frame = r.flag(fo, "randomizePerFrame", false);
    }

    const ser::Value* iv = r.at(root, "InheritVelocityModule");
    if (r.flag(iv, "enabled", false)) {
        InheritVelocityModule& im = c.inherit_velocity.ensure();
        im.enabled = true;
        im.mode = r.i32(iv, "m_Mode", 0);
        r.min_max(iv, "m_Curve", im.curve);
    }

    const ser::Value* col = r.at(root, "ColorModule");
    if (r.flag(col, "enabled", false)) {
        ColorModule& cm = c.color.ensure();
        cm.enabled = true;
        r.min_max_gradient(col, "gradient", cm.gradient);
    }
    const ser::Value* cbs = r.at(root, "ColorBySpeedModule");
    if (r.flag(cbs, "enabled", false)) {
        ColorBySpeedModule& cm = c.color_by_speed.ensure();
        cm.enabled = true;
        r.min_max_gradient(cbs, "gradient", cm.gradient);
        cm.range = r.vec2(cbs, "range", {0, 1});
    }

    const ser::Value* sz = r.at(root, "SizeModule");
    if (r.flag(sz, "enabled", false)) {
        SizeModule& sm = c.size.ensure();
        sm.enabled = true;
        r.min_max(sz, "curve", sm.x);
        r.min_max(sz, "y", sm.y);
        r.min_max(sz, "z", sm.z);
        sm.separate_axes = r.flag(sz, "separateAxes", false);
    }
    const ser::Value* sbs = r.at(root, "SizeBySpeedModule");
    if (r.flag(sbs, "enabled", false)) {
        SizeBySpeedModule& sm = c.size_by_speed.ensure();
        sm.enabled = true;
        r.min_max(sbs, "curve", sm.x);
        r.min_max(sbs, "y", sm.y);
        r.min_max(sbs, "z", sm.z);
        sm.separate_axes = r.flag(sbs, "separateAxes", false);
        sm.range = r.vec2(sbs, "range", {0, 1});
    }

    const ser::Value* rot = r.at(root, "RotationModule");
    if (r.flag(rot, "enabled", false)) {
        RotationModule& rm = c.rotation.ensure();
        rm.enabled = true;
        r.min_max(rot, "x", rm.x);
        r.min_max(rot, "y", rm.y);
        r.min_max(rot, "curve", rm.z);
        rm.separate_axes = r.flag(rot, "separateAxes", false);
    }
    const ser::Value* rbs = r.at(root, "RotationBySpeedModule");
    if (r.flag(rbs, "enabled", false)) {
        RotationBySpeedModule& rm = c.rotation_by_speed.ensure();
        rm.enabled = true;
        r.min_max(rbs, "x", rm.x);
        r.min_max(rbs, "y", rm.y);
        r.min_max(rbs, "curve", rm.z);
        rm.separate_axes = r.flag(rbs, "separateAxes", false);
        rm.range = r.vec2(rbs, "range", {0, 1});
    }

    const ser::Value* no = r.at(root, "NoiseModule");
    if (r.flag(no, "enabled", false)) {
        NoiseModule& nm = c.noise.ensure();
        nm.enabled = true;
        r.min_max(no, "strength", nm.strength);
        r.min_max(no, "strengthY", nm.strength_y);
        r.min_max(no, "strengthZ", nm.strength_z);
        nm.separate_axes = r.flag(no, "separateAxes", false);
        nm.frequency = r.f32(no, "frequency", 0.5f);
        nm.damping = r.flag(no, "damping", true);
        nm.octaves = r.i32(no, "octaves", 1);
        nm.octave_multiplier = r.f32(no, "octaveMultiplier", 0.5f);
        nm.octave_scale = r.f32(no, "octaveScale", 2);
        r.min_max(no, "scrollSpeed", nm.scroll_speed);
        r.min_max(no, "positionAmount", nm.position_amount);
        r.min_max(no, "rotationAmount", nm.rotation_amount);
        r.min_max(no, "sizeAmount", nm.size_amount);
    }

    const ser::Value* uv = r.at(root, "UVModule");
    if (r.flag(uv, "enabled", false)) {
        TextureSheetModule& ts = c.texture_sheet.ensure();
        ts.enabled = true;
        ts.mode = r.i32(uv, "mode", 0);
        ts.time_mode = r.i32(uv, "timeMode", 0);
        ts.fps = r.f32(uv, "fps", 30);
        r.min_max(uv, "frameOverTime", ts.frame_over_time);
        r.min_max(uv, "startFrame", ts.start_frame);
        ts.speed_range = r.vec2(uv, "speedRange", {0, 1});
        ts.tiles_x = r.i32(uv, "tilesX", 1);
        ts.tiles_y = r.i32(uv, "tilesY", 1);
        ts.animation_type = r.i32(uv, "animationType", 0);
        ts.row_index = r.i32(uv, "rowIndex", 0);
        ts.cycles = r.f32(uv, "cycles", 1);
        ts.row_mode = r.i32(uv, "rowMode", r.flag(uv, "randomRow", true) ? 1 : 0);
        ts.flip_u = r.f32(uv, "flipU", 0);
        ts.flip_v = r.f32(uv, "flipV", 0);
        if (ts.mode == 1) {
            if (const ser::Value* sprites = r.at(uv, "sprites"); sprites && sprites->kind == ser::Value::Kind::Array) {
                for (const ser::Value& e : sprites->items) {
                    const int32_t id = r.object_id(&e, "sprite");
                    if (id) ts.sprite_ids.push_back(id);
                }
            }
        }
    }

    const ser::Value* sub = r.at(root, "SubModule");
    if (r.flag(sub, "enabled", false)) {
        SubEmittersModule& sm = c.sub_emitters.ensure();
        sm.enabled = true;
        if (const ser::Value* list = r.at(sub, "subEmitters"); list && list->kind == ser::Value::Kind::Array) {
            for (const ser::Value& e : list->items) {
                SubEmitter se;
                se.system_id = r.object_id(&e, "emitter");
                se.type = r.i32(&e, "type", 0);
                se.properties = r.i32(&e, "properties", 0);
                se.probability = r.f32(&e, "emitProbability", 1);
                if (se.system_id) sm.emitters.push_back(se);
            }
        }
    }
    c.trails_enabled = r.flag(r.at(root, "TrailModule"), "enabled", false);
}

Object* load_system(ser::ObjectHandle h) {
    ser::Value v;
    if (!assets::db().walk(h, v).ok) return nullptr;
    const ser::TypeTree* tree = h.file->layout(*h.info).tree;
    if (!tree) return nullptr;
    auto* ps = new ParticleSystem();
    ps->managed_class = assets::engine_class(int32_t(ClassID::ParticleSystem));
    // Adopted before reading PPtrs: a sub-emitter or custom space may point back here.
    assets::adopt(h, ps);
    Reader r{*tree, h};
    read_config(r, v, ps->edit());
    const int32_t go = r.object_id(&v, "m_GameObject");
    (void)go;  // the GameObject attaches its components itself (assets/scene.cpp)
    return ps;
}

Object* load_renderer(ser::ObjectHandle h) {
    ser::Value v;
    if (!assets::db().walk(h, v).ok) return nullptr;
    const ser::TypeTree* tree = h.file->layout(*h.info).tree;
    if (!tree) return nullptr;
    auto* pr = new ParticleSystemRenderer();
    pr->managed_class = assets::engine_class(int32_t(ClassID::ParticleSystemRenderer));
    assets::adopt(h, pr);
    render::load_renderer_fields(pr, h, v, *tree);
    Reader r{*tree, h};
    const ser::Value* root = &v;
    pr->render_mode = r.i32(root, "m_RenderMode", 0);
    pr->sort_mode = r.i32(root, "m_SortMode", 0);
    pr->render_alignment = r.i32(root, "m_RenderAlignment", 0);
    pr->min_particle_size = r.f32(root, "m_MinParticleSize", 0);
    pr->max_particle_size = r.f32(root, "m_MaxParticleSize", 0.5f);
    pr->camera_velocity_scale = r.f32(root, "m_CameraVelocityScale", 0);
    pr->velocity_scale = r.f32(root, "m_VelocityScale", 0);
    pr->length_scale = r.f32(root, "m_LengthScale", 2);
    pr->sorting_fudge = r.f32(root, "m_SortingFudge", 0);
    pr->normal_direction = r.f32(root, "m_NormalDirection", 1);
    pr->shadow_bias = r.f32(root, "m_ShadowBias", 0);
    pr->pivot = r.vec3(root, "m_Pivot", {0, 0, 0});
    pr->flip = r.vec3(root, "m_Flip", {0, 0, 0});
    pr->allow_roll = r.flag(root, "m_AllowRoll", true);
    pr->freeform_stretching = r.flag(root, "m_FreeformStretching", false);
    pr->rotate_with_stretch_direction = r.flag(root, "m_RotateWithStretchDirection", true);
    pr->enable_gpu_instancing = r.flag(root, "m_EnableGPUInstancing", true);
    pr->apply_active_color_space = r.flag(root, "m_ApplyActiveColorSpace", true);
    return pr;
}

// --- AddComponent and Instantiate -------------------------------------------------------------------------------

Component* make_system() {
    auto* ps = new ParticleSystem();
    // A new system's defaults: Unity's AddComponent<ParticleSystem>() (cone, 10 per second, 5 s lifetime).
    return ps;
}

Component* make_renderer() {
    auto* pr = new ParticleSystemRenderer();
    if (render::Material* def = render::default_sprite_material()) pr->shared_materials.push_back(def);
    return pr;
}

const bool g_registered = [] {
    assets::register_factory(ClassID::ParticleSystem, load_system);
    assets::register_factory(ClassID::ParticleSystemRenderer, load_renderer);
    player::register_component_maker("UnityEngine.ParticleSystem", make_system, clone_component);
    player::register_component_maker("UnityEngine.ParticleSystemRenderer", make_renderer, clone_component);
    return true;
}();

}  // namespace

Component* clone_component(const Component* src) {
    if (!src) return nullptr;
    if (auto* s = dynamic_cast<const ParticleSystem*>(src)) {
        auto* d = new ParticleSystem();
        d->config = s->config;  // shared until either is written (edit())
        return d;
    }
    if (auto* s = dynamic_cast<const ParticleSystemRenderer*>(src)) {
        auto* d = new ParticleSystemRenderer();
        render::copy_renderer_fields(s, d);
        d->render_mode = s->render_mode;
        d->sort_mode = s->sort_mode;
        d->render_alignment = s->render_alignment;
        d->min_particle_size = s->min_particle_size;
        d->max_particle_size = s->max_particle_size;
        d->camera_velocity_scale = s->camera_velocity_scale;
        d->velocity_scale = s->velocity_scale;
        d->length_scale = s->length_scale;
        d->sorting_fudge = s->sorting_fudge;
        d->normal_direction = s->normal_direction;
        d->shadow_bias = s->shadow_bias;
        d->pivot = s->pivot;
        d->flip = s->flip;
        d->allow_roll = s->allow_roll;
        d->freeform_stretching = s->freeform_stretching;
        d->rotate_with_stretch_direction = s->rotate_with_stretch_direction;
        d->enable_gpu_instancing = s->enable_gpu_instancing;
        d->apply_active_color_space = s->apply_active_color_space;
        d->mesh_id = s->mesh_id;
        return d;
    }
    return nullptr;
}

void remap_references(ParticleSystem* ps, const std::unordered_map<int32_t, int32_t>& ids) {
    if (!ps) return;
    auto mapped = [&](int32_t id) {
        auto it = id ? ids.find(id) : ids.end();
        return it != ids.end() ? it->second : id;
    };
    const SystemConfig& c = ps->cfg();
    bool changed = mapped(c.main.custom_space_id) != c.main.custom_space_id ||
                   mapped(c.shape.sprite_renderer_id) != c.shape.sprite_renderer_id;
    if (c.sub_emitters)
        for (const SubEmitter& e : c.sub_emitters.raw()->emitters) changed = changed || mapped(e.system_id) != e.system_id;
    if (!changed) return;
    SystemConfig& w = ps->edit();
    w.main.custom_space_id = mapped(w.main.custom_space_id);
    w.shape.sprite_renderer_id = mapped(w.shape.sprite_renderer_id);
    if (w.sub_emitters)
        for (SubEmitter& e : w.sub_emitters.ensure().emitters) e.system_id = mapped(e.system_id);
}

}  // namespace radical::particles
