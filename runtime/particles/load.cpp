// ParticleSystem and ParticleSystemRenderer from serialized data (scenes and prefabs), and their copies for
// AddComponent and Instantiate. Read through compiled FieldTables so unused modules and fields are skipped in bulk
// without allocating a serialize::Value tree; missing fields keep Unity's defaults.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <memory>

#include "assets/assets.h"
#include "core/log.h"
#include "particles/particles.h"
#include "player/player.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"

namespace radical::particles {

namespace {

namespace ser = serialize;
namespace u = serialize::unity;

#define SER_FLD(T, path, kind, m) RADICAL_SER_FIELD_OPT(T, path, kind, m)
#define SER_STRUCT(T, path, m, sub) RADICAL_SER_STRUCT_OPT(T, path, m, sub)
#define SER_ARRAY(T, path, m, ops) RADICAL_SER_ARRAY_OPT(T, path, m, ops)
#define SER_TABLE(var, name, fields) \
    const ser::FieldTable var = {name, fields, static_cast<uint32_t>(sizeof(fields) / sizeof(fields[0]))}

const ser::Field kPPtrElemFields[] = {{"", ser::FieldKind::Struct, 0, &u::PPtr::kFields}};
const ser::FieldTable kPPtrElemTable = {"PPtr", kPPtrElemFields, 1};
const ser::ArrayOps kPPtrVecOps = {&kPPtrElemTable, ser::vec_resize<std::vector<u::PPtr>>,
                                   ser::vec_at<std::vector<u::PPtr>>};

// ColorRGBA: Unity 2018+ stores r/g/b/a floats; older versions pack rgba into one uint32.
struct ColorData {
    float r = 0, g = 0, b = 0, a = 0;
    uint64_t rgba = ~uint64_t(0);
    ColorData() = default;
    ColorData(float r_, float g_, float b_, float a_) : r(r_), g(g_), b(b_), a(a_) {}
};
const ser::Field kColorDataFields[] = {
    SER_FLD(ColorData, "r", F32, r),
    SER_FLD(ColorData, "g", F32, g),
    SER_FLD(ColorData, "b", F32, b),
    SER_FLD(ColorData, "a", F32, a),
    SER_FLD(ColorData, "rgba", U64, rgba),
};
SER_TABLE(kColorDataTable, "ColorRGBA", kColorDataFields);

Color to_color(const ColorData& d) {
    if (d.rgba != ~uint64_t(0)) {
        const uint32_t c = uint32_t(d.rgba);
        return {float(c & 255) / 255.0f, float((c >> 8) & 255) / 255.0f, float((c >> 16) & 255) / 255.0f,
                float(c >> 24) / 255.0f};
    }
    return {d.r, d.g, d.b, d.a};
}

struct KeyframeData {
    float time = 0, value = 0, in_slope = 0, out_slope = 0;
    int32_t weighted_mode = 0;
    float in_weight = 1.0f / 3, out_weight = 1.0f / 3;
};
const ser::Field kKeyframeFields[] = {
    SER_FLD(KeyframeData, "time", F32, time),
    SER_FLD(KeyframeData, "value", F32, value),
    SER_FLD(KeyframeData, "inSlope", F32, in_slope),
    SER_FLD(KeyframeData, "outSlope", F32, out_slope),
    SER_FLD(KeyframeData, "weightedMode", I32, weighted_mode),
    SER_FLD(KeyframeData, "inWeight", F32, in_weight),
    SER_FLD(KeyframeData, "outWeight", F32, out_weight),
};
SER_TABLE(kKeyframeTable, "Keyframe", kKeyframeFields);
const ser::ArrayOps kKeyframeVecOps = {&kKeyframeTable, ser::vec_resize<std::vector<KeyframeData>>,
                                       ser::vec_at<std::vector<KeyframeData>>};

struct AnimCurveData {
    std::vector<KeyframeData> keys;
};
const ser::Field kAnimCurveFields[] = {
    SER_ARRAY(AnimCurveData, "m_Curve", keys, &kKeyframeVecOps),
};
SER_TABLE(kAnimCurveTable, "AnimationCurve", kAnimCurveFields);

struct MinMaxCurveData {
    int32_t mode = kConstant;
    float scalar = 0, min_scalar = 0;
    AnimCurveData max_curve;
    AnimCurveData min_curve;
    MinMaxCurveData() = default;
    explicit MinMaxCurveData(float v) : scalar(v), min_scalar(v) {}
};
const ser::Field kMinMaxCurveFields[] = {
    SER_FLD(MinMaxCurveData, "minMaxState", I32, mode),
    SER_FLD(MinMaxCurveData, "scalar", F32, scalar),
    SER_FLD(MinMaxCurveData, "minScalar", F32, min_scalar),
    SER_STRUCT(MinMaxCurveData, "maxCurve", max_curve, &kAnimCurveTable),
    SER_STRUCT(MinMaxCurveData, "minCurve", min_curve, &kAnimCurveTable),
};
SER_TABLE(kMinMaxCurveTable, "MinMaxCurve", kMinMaxCurveFields);

struct GradientData {
    int32_t mode = -1;
    int32_t color_count = -1;
    int32_t alpha_count = -1;
    ColorData key0, key1, key2, key3, key4, key5, key6, key7;
    uint32_t ctime0 = 0, ctime1 = 0, ctime2 = 0, ctime3 = 0, ctime4 = 0, ctime5 = 0, ctime6 = 0, ctime7 = 0;
    uint32_t atime0 = 0, atime1 = 0, atime2 = 0, atime3 = 0, atime4 = 0, atime5 = 0, atime6 = 0, atime7 = 0;
    bool present() const { return mode >= 0 || color_count >= 0 || alpha_count >= 0; }
};
const ser::Field kGradientFields[] = {
    SER_FLD(GradientData, "m_Mode", I32, mode),
    SER_FLD(GradientData, "m_NumColorKeys", I32, color_count),
    SER_FLD(GradientData, "m_NumAlphaKeys", I32, alpha_count),
    SER_STRUCT(GradientData, "key0", key0, &kColorDataTable),
    SER_STRUCT(GradientData, "key1", key1, &kColorDataTable),
    SER_STRUCT(GradientData, "key2", key2, &kColorDataTable),
    SER_STRUCT(GradientData, "key3", key3, &kColorDataTable),
    SER_STRUCT(GradientData, "key4", key4, &kColorDataTable),
    SER_STRUCT(GradientData, "key5", key5, &kColorDataTable),
    SER_STRUCT(GradientData, "key6", key6, &kColorDataTable),
    SER_STRUCT(GradientData, "key7", key7, &kColorDataTable),
    SER_FLD(GradientData, "ctime0", U32, ctime0),
    SER_FLD(GradientData, "ctime1", U32, ctime1),
    SER_FLD(GradientData, "ctime2", U32, ctime2),
    SER_FLD(GradientData, "ctime3", U32, ctime3),
    SER_FLD(GradientData, "ctime4", U32, ctime4),
    SER_FLD(GradientData, "ctime5", U32, ctime5),
    SER_FLD(GradientData, "ctime6", U32, ctime6),
    SER_FLD(GradientData, "ctime7", U32, ctime7),
    SER_FLD(GradientData, "atime0", U32, atime0),
    SER_FLD(GradientData, "atime1", U32, atime1),
    SER_FLD(GradientData, "atime2", U32, atime2),
    SER_FLD(GradientData, "atime3", U32, atime3),
    SER_FLD(GradientData, "atime4", U32, atime4),
    SER_FLD(GradientData, "atime5", U32, atime5),
    SER_FLD(GradientData, "atime6", U32, atime6),
    SER_FLD(GradientData, "atime7", U32, atime7),
};
SER_TABLE(kGradientTable, "Gradient", kGradientFields);

struct MinMaxGradientData {
    int32_t mode = kColor;
    ColorData min_color{1, 1, 1, 1};
    ColorData max_color{1, 1, 1, 1};
    GradientData max_gradient;
    GradientData min_gradient;
};
const ser::Field kMinMaxGradientFields[] = {
    SER_FLD(MinMaxGradientData, "minMaxState", I32, mode),
    SER_STRUCT(MinMaxGradientData, "minColor", min_color, &kColorDataTable),
    SER_STRUCT(MinMaxGradientData, "maxColor", max_color, &kColorDataTable),
    SER_STRUCT(MinMaxGradientData, "maxGradient", max_gradient, &kGradientTable),
    SER_STRUCT(MinMaxGradientData, "minGradient", min_gradient, &kGradientTable),
};
SER_TABLE(kMinMaxGradientTable, "MinMaxGradient", kMinMaxGradientFields);

struct MultiModeData {
    float value = 0;
    int32_t mode = 0;
    float spread = 0;
    MinMaxCurveData speed{1.0f};
    MultiModeData() = default;
    explicit MultiModeData(float v) : value(v) {}
};
const ser::Field kMultiModeFields[] = {
    SER_FLD(MultiModeData, "value", F32, value),
    SER_FLD(MultiModeData, "mode", I32, mode),
    SER_FLD(MultiModeData, "spread", F32, spread),
    SER_STRUCT(MultiModeData, "speed", speed, &kMinMaxCurveTable),
};
SER_TABLE(kMultiModeTable, "MultiModeParameter", kMultiModeFields);

struct BurstData {
    float time = 0;
    MinMaxCurveData count{30.0f};
    int32_t cycles = 1;
    float interval = 0.01f;
    float probability = 1;
};
const ser::Field kBurstFields[] = {
    SER_FLD(BurstData, "time", F32, time),
    SER_STRUCT(BurstData, "countCurve", count, &kMinMaxCurveTable),
    SER_FLD(BurstData, "cycleCount", I32, cycles),
    SER_FLD(BurstData, "repeatInterval", F32, interval),
    SER_FLD(BurstData, "probability", F32, probability),
};
SER_TABLE(kBurstTable, "ParticleSystemEmissionBurst", kBurstFields);
const ser::ArrayOps kBurstVecOps = {&kBurstTable, ser::vec_resize<std::vector<BurstData>>,
                                    ser::vec_at<std::vector<BurstData>>};

struct InitialModuleData {
    MinMaxCurveData start_lifetime{5.0f};
    MinMaxCurveData start_speed{5.0f};
    MinMaxGradientData start_color;
    MinMaxCurveData start_size{1.0f};
    MinMaxCurveData start_size_y{1.0f};
    MinMaxCurveData start_size_z{1.0f};
    MinMaxCurveData start_rotation_x{0.0f};
    MinMaxCurveData start_rotation_y{0.0f};
    MinMaxCurveData start_rotation{0.0f};
    float flip_rotation = 0;
    int32_t max_particles = 1000;
    u::Vector3 custom_emitter_velocity{0, 0, 0};
    bool size3d = false;
    bool rotation3d = false;
    MinMaxCurveData gravity_modifier{0.0f};
};
const ser::Field kInitialModuleFields[] = {
    SER_STRUCT(InitialModuleData, "startLifetime", start_lifetime, &kMinMaxCurveTable),
    SER_STRUCT(InitialModuleData, "startSpeed", start_speed, &kMinMaxCurveTable),
    SER_STRUCT(InitialModuleData, "startColor", start_color, &kMinMaxGradientTable),
    SER_STRUCT(InitialModuleData, "startSize", start_size, &kMinMaxCurveTable),
    SER_STRUCT(InitialModuleData, "startSizeY", start_size_y, &kMinMaxCurveTable),
    SER_STRUCT(InitialModuleData, "startSizeZ", start_size_z, &kMinMaxCurveTable),
    SER_STRUCT(InitialModuleData, "startRotationX", start_rotation_x, &kMinMaxCurveTable),
    SER_STRUCT(InitialModuleData, "startRotationY", start_rotation_y, &kMinMaxCurveTable),
    SER_STRUCT(InitialModuleData, "startRotation", start_rotation, &kMinMaxCurveTable),
    SER_FLD(InitialModuleData, "randomizeRotationDirection", F32, flip_rotation),
    SER_FLD(InitialModuleData, "maxNumParticles", I32, max_particles),
    SER_STRUCT(InitialModuleData, "customEmitterVelocity", custom_emitter_velocity, &u::Vector3::kFields),
    SER_FLD(InitialModuleData, "size3D", Bool, size3d),
    SER_FLD(InitialModuleData, "rotation3D", Bool, rotation3d),
    SER_STRUCT(InitialModuleData, "gravityModifier", gravity_modifier, &kMinMaxCurveTable),
};
SER_TABLE(kInitialModuleTable, "InitialModule", kInitialModuleFields);

struct EmissionModuleData {
    bool enabled = true;
    MinMaxCurveData rate_over_time{10.0f};
    MinMaxCurveData rate_over_distance{0.0f};
    int32_t burst_count = -1;
    std::vector<BurstData> bursts;
};
const ser::Field kEmissionModuleFields[] = {
    SER_FLD(EmissionModuleData, "enabled", Bool, enabled),
    SER_STRUCT(EmissionModuleData, "rateOverTime", rate_over_time, &kMinMaxCurveTable),
    SER_STRUCT(EmissionModuleData, "rateOverDistance", rate_over_distance, &kMinMaxCurveTable),
    SER_FLD(EmissionModuleData, "m_BurstCount", I32, burst_count),
    SER_ARRAY(EmissionModuleData, "m_Bursts", bursts, &kBurstVecOps),
};
SER_TABLE(kEmissionModuleTable, "EmissionModule", kEmissionModuleFields);

struct ShapeModuleData {
    bool enabled = true;
    int32_t type = kCone;
    float angle = 25;
    float length = 5;
    u::Vector3 box_thickness{0, 0, 0};
    float radius_thickness = 1;
    float donut_radius = 0.2f;
    u::Vector3 position{0, 0, 0};
    u::Vector3 rotation{0, 0, 0};
    u::Vector3 scale{1, 1, 1};
    MultiModeData radius{1.0f};
    float radius_legacy = std::numeric_limits<float>::quiet_NaN();
    MultiModeData arc{360.0f};
    float arc_legacy = std::numeric_limits<float>::quiet_NaN();
    float random_direction = 0;
    float spherical_direction = 0;
    float random_position = 0;
    bool align_to_direction = false;
    int32_t placement_mode = 0;
    int32_t mesh_shape_type_alt = -1;
    int32_t mesh_material_index = 0;
    float mesh_normal_offset = 0;
    float mesh_scale_legacy = std::numeric_limits<float>::quiet_NaN();
    bool use_mesh_material_index = false;
    bool use_mesh_colors = true;
    u::PPtr mesh;
    u::PPtr mesh_renderer;
    u::PPtr skinned_mesh_renderer;
    u::PPtr sprite;
    u::PPtr sprite_renderer;
};
const ser::Field kShapeModuleFields[] = {
    SER_FLD(ShapeModuleData, "enabled", Bool, enabled),
    SER_FLD(ShapeModuleData, "type", I32, type),
    SER_FLD(ShapeModuleData, "angle", F32, angle),
    SER_FLD(ShapeModuleData, "length", F32, length),
    SER_STRUCT(ShapeModuleData, "boxThickness", box_thickness, &u::Vector3::kFields),
    SER_FLD(ShapeModuleData, "radiusThickness", F32, radius_thickness),
    SER_FLD(ShapeModuleData, "donutRadius", F32, donut_radius),
    SER_STRUCT(ShapeModuleData, "m_Position", position, &u::Vector3::kFields),
    SER_STRUCT(ShapeModuleData, "m_Rotation", rotation, &u::Vector3::kFields),
    SER_STRUCT(ShapeModuleData, "m_Scale", scale, &u::Vector3::kFields),
    SER_STRUCT(ShapeModuleData, "radius", radius, &kMultiModeTable),
    SER_FLD(ShapeModuleData, "radius", F32, radius_legacy),
    SER_STRUCT(ShapeModuleData, "arc", arc, &kMultiModeTable),
    SER_FLD(ShapeModuleData, "arc", F32, arc_legacy),
    SER_FLD(ShapeModuleData, "randomDirectionAmount", F32, random_direction),
    SER_FLD(ShapeModuleData, "sphericalDirectionAmount", F32, spherical_direction),
    SER_FLD(ShapeModuleData, "randomPositionAmount", F32, random_position),
    SER_FLD(ShapeModuleData, "alignToDirection", Bool, align_to_direction),
    SER_FLD(ShapeModuleData, "placementMode", I32, placement_mode),
    SER_FLD(ShapeModuleData, "m_MeshShapeType", I32, mesh_shape_type_alt),
    SER_FLD(ShapeModuleData, "m_MeshMaterialIndex", I32, mesh_material_index),
    SER_FLD(ShapeModuleData, "m_MeshNormalOffset", F32, mesh_normal_offset),
    SER_FLD(ShapeModuleData, "m_MeshScale", F32, mesh_scale_legacy),
    SER_FLD(ShapeModuleData, "m_UseMeshMaterialIndex", Bool, use_mesh_material_index),
    SER_FLD(ShapeModuleData, "m_UseMeshColors", Bool, use_mesh_colors),
    SER_STRUCT(ShapeModuleData, "m_Mesh", mesh, &u::PPtr::kFields),
    SER_STRUCT(ShapeModuleData, "m_MeshRenderer", mesh_renderer, &u::PPtr::kFields),
    SER_STRUCT(ShapeModuleData, "m_SkinnedMeshRenderer", skinned_mesh_renderer, &u::PPtr::kFields),
    SER_STRUCT(ShapeModuleData, "m_Sprite", sprite, &u::PPtr::kFields),
    SER_STRUCT(ShapeModuleData, "m_SpriteRenderer", sprite_renderer, &u::PPtr::kFields),
};
SER_TABLE(kShapeModuleTable, "ShapeModule", kShapeModuleFields);

struct VelocityModuleData {
    bool enabled = false;
    MinMaxCurveData x, y, z, orbital_x, orbital_y, orbital_z, offset_x, offset_y, offset_z, radial;
    MinMaxCurveData speed_modifier{1.0f};
    bool world_space = false;
};
const ser::Field kVelocityModuleFields[] = {
    SER_FLD(VelocityModuleData, "enabled", Bool, enabled),
    SER_STRUCT(VelocityModuleData, "x", x, &kMinMaxCurveTable),
    SER_STRUCT(VelocityModuleData, "y", y, &kMinMaxCurveTable),
    SER_STRUCT(VelocityModuleData, "z", z, &kMinMaxCurveTable),
    SER_STRUCT(VelocityModuleData, "orbitalX", orbital_x, &kMinMaxCurveTable),
    SER_STRUCT(VelocityModuleData, "orbitalY", orbital_y, &kMinMaxCurveTable),
    SER_STRUCT(VelocityModuleData, "orbitalZ", orbital_z, &kMinMaxCurveTable),
    SER_STRUCT(VelocityModuleData, "orbitalOffsetX", offset_x, &kMinMaxCurveTable),
    SER_STRUCT(VelocityModuleData, "orbitalOffsetY", offset_y, &kMinMaxCurveTable),
    SER_STRUCT(VelocityModuleData, "orbitalOffsetZ", offset_z, &kMinMaxCurveTable),
    SER_STRUCT(VelocityModuleData, "radial", radial, &kMinMaxCurveTable),
    SER_STRUCT(VelocityModuleData, "speedModifier", speed_modifier, &kMinMaxCurveTable),
    SER_FLD(VelocityModuleData, "inWorldSpace", Bool, world_space),
};
SER_TABLE(kVelocityModuleTable, "VelocityModule", kVelocityModuleFields);

struct ClampVelocityModuleData {
    bool enabled = false;
    MinMaxCurveData x{1.0f}, y{1.0f}, z{1.0f}, magnitude{1.0f}, drag{0.0f};
    bool separate_axes = false;
    bool world_space = false;
    float dampen = 0;
    bool multiply_drag_by_size = true;
    bool multiply_drag_by_velocity = true;
};
const ser::Field kClampVelocityModuleFields[] = {
    SER_FLD(ClampVelocityModuleData, "enabled", Bool, enabled),
    SER_STRUCT(ClampVelocityModuleData, "x", x, &kMinMaxCurveTable),
    SER_STRUCT(ClampVelocityModuleData, "y", y, &kMinMaxCurveTable),
    SER_STRUCT(ClampVelocityModuleData, "z", z, &kMinMaxCurveTable),
    SER_STRUCT(ClampVelocityModuleData, "magnitude", magnitude, &kMinMaxCurveTable),
    SER_STRUCT(ClampVelocityModuleData, "drag", drag, &kMinMaxCurveTable),
    SER_FLD(ClampVelocityModuleData, "separateAxis", Bool, separate_axes),
    SER_FLD(ClampVelocityModuleData, "inWorldSpace", Bool, world_space),
    SER_FLD(ClampVelocityModuleData, "dampen", F32, dampen),
    SER_FLD(ClampVelocityModuleData, "multiplyDragByParticleSize", Bool, multiply_drag_by_size),
    SER_FLD(ClampVelocityModuleData, "multiplyDragByParticleVelocity", Bool, multiply_drag_by_velocity),
};
SER_TABLE(kClampVelocityModuleTable, "ClampVelocityModule", kClampVelocityModuleFields);

struct ForceModuleData {
    bool enabled = false;
    MinMaxCurveData x, y, z;
    bool world_space = false;
    bool randomize_per_frame = false;
};
const ser::Field kForceModuleFields[] = {
    SER_FLD(ForceModuleData, "enabled", Bool, enabled),
    SER_STRUCT(ForceModuleData, "x", x, &kMinMaxCurveTable),
    SER_STRUCT(ForceModuleData, "y", y, &kMinMaxCurveTable),
    SER_STRUCT(ForceModuleData, "z", z, &kMinMaxCurveTable),
    SER_FLD(ForceModuleData, "inWorldSpace", Bool, world_space),
    SER_FLD(ForceModuleData, "randomizePerFrame", Bool, randomize_per_frame),
};
SER_TABLE(kForceModuleTable, "ForceModule", kForceModuleFields);

struct InheritVelocityModuleData {
    bool enabled = false;
    int32_t mode = 0;
    MinMaxCurveData curve;
};
const ser::Field kInheritVelocityModuleFields[] = {
    SER_FLD(InheritVelocityModuleData, "enabled", Bool, enabled),
    SER_FLD(InheritVelocityModuleData, "m_Mode", I32, mode),
    SER_STRUCT(InheritVelocityModuleData, "m_Curve", curve, &kMinMaxCurveTable),
};
SER_TABLE(kInheritVelocityModuleTable, "InheritVelocityModule", kInheritVelocityModuleFields);

struct ColorModuleData {
    bool enabled = false;
    MinMaxGradientData gradient;
};
const ser::Field kColorModuleFields[] = {
    SER_FLD(ColorModuleData, "enabled", Bool, enabled),
    SER_STRUCT(ColorModuleData, "gradient", gradient, &kMinMaxGradientTable),
};
SER_TABLE(kColorModuleTable, "ColorModule", kColorModuleFields);

struct ColorBySpeedModuleData {
    bool enabled = false;
    MinMaxGradientData gradient;
    u::Vector2 range{0, 1};
};
const ser::Field kColorBySpeedModuleFields[] = {
    SER_FLD(ColorBySpeedModuleData, "enabled", Bool, enabled),
    SER_STRUCT(ColorBySpeedModuleData, "gradient", gradient, &kMinMaxGradientTable),
    SER_STRUCT(ColorBySpeedModuleData, "range", range, &u::Vector2::kFields),
};
SER_TABLE(kColorBySpeedModuleTable, "ColorBySpeedModule", kColorBySpeedModuleFields);

struct SizeModuleData {
    bool enabled = false;
    MinMaxCurveData x{1.0f}, y{1.0f}, z{1.0f};
    bool separate_axes = false;
};
const ser::Field kSizeModuleFields[] = {
    SER_FLD(SizeModuleData, "enabled", Bool, enabled),
    SER_STRUCT(SizeModuleData, "curve", x, &kMinMaxCurveTable),
    SER_STRUCT(SizeModuleData, "y", y, &kMinMaxCurveTable),
    SER_STRUCT(SizeModuleData, "z", z, &kMinMaxCurveTable),
    SER_FLD(SizeModuleData, "separateAxes", Bool, separate_axes),
};
SER_TABLE(kSizeModuleTable, "SizeModule", kSizeModuleFields);

struct SizeBySpeedModuleData {
    bool enabled = false;
    MinMaxCurveData x{1.0f}, y{1.0f}, z{1.0f};
    bool separate_axes = false;
    u::Vector2 range{0, 1};
};
const ser::Field kSizeBySpeedModuleFields[] = {
    SER_FLD(SizeBySpeedModuleData, "enabled", Bool, enabled),
    SER_STRUCT(SizeBySpeedModuleData, "curve", x, &kMinMaxCurveTable),
    SER_STRUCT(SizeBySpeedModuleData, "y", y, &kMinMaxCurveTable),
    SER_STRUCT(SizeBySpeedModuleData, "z", z, &kMinMaxCurveTable),
    SER_FLD(SizeBySpeedModuleData, "separateAxes", Bool, separate_axes),
    SER_STRUCT(SizeBySpeedModuleData, "range", range, &u::Vector2::kFields),
};
SER_TABLE(kSizeBySpeedModuleTable, "SizeBySpeedModule", kSizeBySpeedModuleFields);

struct RotationModuleData {
    bool enabled = false;
    MinMaxCurveData x, y, z;
    bool separate_axes = false;
};
const ser::Field kRotationModuleFields[] = {
    SER_FLD(RotationModuleData, "enabled", Bool, enabled),
    SER_STRUCT(RotationModuleData, "x", x, &kMinMaxCurveTable),
    SER_STRUCT(RotationModuleData, "y", y, &kMinMaxCurveTable),
    SER_STRUCT(RotationModuleData, "curve", z, &kMinMaxCurveTable),
    SER_FLD(RotationModuleData, "separateAxes", Bool, separate_axes),
};
SER_TABLE(kRotationModuleTable, "RotationModule", kRotationModuleFields);

struct RotationBySpeedModuleData {
    bool enabled = false;
    MinMaxCurveData x, y, z;
    bool separate_axes = false;
    u::Vector2 range{0, 1};
};
const ser::Field kRotationBySpeedModuleFields[] = {
    SER_FLD(RotationBySpeedModuleData, "enabled", Bool, enabled),
    SER_STRUCT(RotationBySpeedModuleData, "x", x, &kMinMaxCurveTable),
    SER_STRUCT(RotationBySpeedModuleData, "y", y, &kMinMaxCurveTable),
    SER_STRUCT(RotationBySpeedModuleData, "curve", z, &kMinMaxCurveTable),
    SER_FLD(RotationBySpeedModuleData, "separateAxes", Bool, separate_axes),
    SER_STRUCT(RotationBySpeedModuleData, "range", range, &u::Vector2::kFields),
};
SER_TABLE(kRotationBySpeedModuleTable, "RotationBySpeedModule", kRotationBySpeedModuleFields);

struct NoiseModuleData {
    bool enabled = false;
    MinMaxCurveData strength{1.0f}, strength_y{1.0f}, strength_z{1.0f};
    bool separate_axes = false;
    float frequency = 0.5f;
    bool damping = true;
    int32_t octaves = 1;
    float octave_multiplier = 0.5f;
    float octave_scale = 2;
    MinMaxCurveData scroll_speed;
    MinMaxCurveData position_amount{1.0f}, rotation_amount, size_amount;
};
const ser::Field kNoiseModuleFields[] = {
    SER_FLD(NoiseModuleData, "enabled", Bool, enabled),
    SER_STRUCT(NoiseModuleData, "strength", strength, &kMinMaxCurveTable),
    SER_STRUCT(NoiseModuleData, "strengthY", strength_y, &kMinMaxCurveTable),
    SER_STRUCT(NoiseModuleData, "strengthZ", strength_z, &kMinMaxCurveTable),
    SER_FLD(NoiseModuleData, "separateAxes", Bool, separate_axes),
    SER_FLD(NoiseModuleData, "frequency", F32, frequency),
    SER_FLD(NoiseModuleData, "damping", Bool, damping),
    SER_FLD(NoiseModuleData, "octaves", I32, octaves),
    SER_FLD(NoiseModuleData, "octaveMultiplier", F32, octave_multiplier),
    SER_FLD(NoiseModuleData, "octaveScale", F32, octave_scale),
    SER_STRUCT(NoiseModuleData, "scrollSpeed", scroll_speed, &kMinMaxCurveTable),
    SER_STRUCT(NoiseModuleData, "positionAmount", position_amount, &kMinMaxCurveTable),
    SER_STRUCT(NoiseModuleData, "rotationAmount", rotation_amount, &kMinMaxCurveTable),
    SER_STRUCT(NoiseModuleData, "sizeAmount", size_amount, &kMinMaxCurveTable),
};
SER_TABLE(kNoiseModuleTable, "NoiseModule", kNoiseModuleFields);

struct SpriteDataEntry {
    u::PPtr sprite;
};
const ser::Field kSpriteDataEntryFields[] = {
    SER_STRUCT(SpriteDataEntry, "sprite", sprite, &u::PPtr::kFields),
};
SER_TABLE(kSpriteDataEntryTable, "SpriteData", kSpriteDataEntryFields);
const ser::ArrayOps kSpriteDataVecOps = {&kSpriteDataEntryTable, ser::vec_resize<std::vector<SpriteDataEntry>>,
                                         ser::vec_at<std::vector<SpriteDataEntry>>};

struct UVModuleData {
    bool enabled = false;
    int32_t mode = 0;
    int32_t time_mode = 0;
    float fps = 30;
    MinMaxCurveData frame_over_time, start_frame;
    u::Vector2 speed_range{0, 1};
    int32_t tiles_x = 1, tiles_y = 1;
    int32_t animation_type = 0;
    int32_t row_index = 0;
    float cycles = 1;
    int32_t row_mode = -1;
    bool random_row = true;
    float flip_u = 0, flip_v = 0;
    std::vector<SpriteDataEntry> sprites;
};
const ser::Field kUVModuleFields[] = {
    SER_FLD(UVModuleData, "enabled", Bool, enabled),
    SER_FLD(UVModuleData, "mode", I32, mode),
    SER_FLD(UVModuleData, "timeMode", I32, time_mode),
    SER_FLD(UVModuleData, "fps", F32, fps),
    SER_STRUCT(UVModuleData, "frameOverTime", frame_over_time, &kMinMaxCurveTable),
    SER_STRUCT(UVModuleData, "startFrame", start_frame, &kMinMaxCurveTable),
    SER_STRUCT(UVModuleData, "speedRange", speed_range, &u::Vector2::kFields),
    SER_FLD(UVModuleData, "tilesX", I32, tiles_x),
    SER_FLD(UVModuleData, "tilesY", I32, tiles_y),
    SER_FLD(UVModuleData, "animationType", I32, animation_type),
    SER_FLD(UVModuleData, "rowIndex", I32, row_index),
    SER_FLD(UVModuleData, "cycles", F32, cycles),
    SER_FLD(UVModuleData, "rowMode", I32, row_mode),
    SER_FLD(UVModuleData, "randomRow", Bool, random_row),
    SER_FLD(UVModuleData, "flipU", F32, flip_u),
    SER_FLD(UVModuleData, "flipV", F32, flip_v),
    SER_ARRAY(UVModuleData, "sprites", sprites, &kSpriteDataVecOps),
};
SER_TABLE(kUVModuleTable, "UVModule", kUVModuleFields);

struct SubEmitterEntry {
    u::PPtr emitter;
    int32_t type = 0;
    int32_t properties = 0;
    float probability = 1;
};
const ser::Field kSubEmitterEntryFields[] = {
    SER_STRUCT(SubEmitterEntry, "emitter", emitter, &u::PPtr::kFields),
    SER_FLD(SubEmitterEntry, "type", I32, type),
    SER_FLD(SubEmitterEntry, "properties", I32, properties),
    SER_FLD(SubEmitterEntry, "emitProbability", F32, probability),
};
SER_TABLE(kSubEmitterEntryTable, "SubEmitterData", kSubEmitterEntryFields);
const ser::ArrayOps kSubEmitterVecOps = {&kSubEmitterEntryTable, ser::vec_resize<std::vector<SubEmitterEntry>>,
                                         ser::vec_at<std::vector<SubEmitterEntry>>};

struct SubModuleData {
    bool enabled = false;
    std::vector<SubEmitterEntry> sub_emitters;
};
const ser::Field kSubModuleFields[] = {
    SER_FLD(SubModuleData, "enabled", Bool, enabled),
    SER_ARRAY(SubModuleData, "subEmitters", sub_emitters, &kSubEmitterVecOps),
};
SER_TABLE(kSubModuleTable, "SubModule", kSubModuleFields);

struct TrailModuleData {
    bool enabled = false;
};
const ser::Field kTrailModuleFields[] = {
    SER_FLD(TrailModuleData, "enabled", Bool, enabled),
};
SER_TABLE(kTrailModuleTable, "TrailModule", kTrailModuleFields);

struct CollisionModuleData {
    bool enabled = false;
    int32_t type = 0;
    int32_t mode = 0;
    float collider_force = 0.0f;
    bool multiply_collider_force_by_particle_size = false;
    bool multiply_collider_force_by_particle_speed = false;
    bool multiply_collider_force_by_collision_angle = false;
    std::vector<u::PPtr> planes;
    u::PPtr plane0, plane1, plane2, plane3, plane4, plane5;
    MinMaxCurveData dampen{0.0f};
    MinMaxCurveData bounce{1.0f};
    MinMaxCurveData lifetime_loss{0.0f};
    float min_kill_speed = 0.0f;
    float max_kill_speed = 10000.0f;
    float radius_scale = 1.0f;
    uint32_t collides_with = 0xffffffffu;
    int32_t max_collision_shapes = 256;
    int32_t quality = 0;
    float voxel_size = 0.5f;
    bool send_collision_messages = false;
    bool enable_dynamic_colliders = true;
    bool interior_collisions = false;
};
const ser::Field kCollisionModuleFields[] = {
    SER_FLD(CollisionModuleData, "enabled", Bool, enabled),
    SER_FLD(CollisionModuleData, "type", I32, type),
    SER_FLD(CollisionModuleData, "collisionMode", I32, mode),
    SER_FLD(CollisionModuleData, "colliderForce", F32, collider_force),
    SER_FLD(CollisionModuleData, "multiplyColliderForceByParticleSize", Bool, multiply_collider_force_by_particle_size),
    SER_FLD(CollisionModuleData, "multiplyColliderForceByParticleSpeed", Bool,
            multiply_collider_force_by_particle_speed),
    SER_FLD(CollisionModuleData, "multiplyColliderForceByCollisionAngle", Bool,
            multiply_collider_force_by_collision_angle),
    SER_ARRAY(CollisionModuleData, "m_Planes", planes, &kPPtrVecOps),
    SER_STRUCT(CollisionModuleData, "plane0", plane0, &u::PPtr::kFields),
    SER_STRUCT(CollisionModuleData, "plane1", plane1, &u::PPtr::kFields),
    SER_STRUCT(CollisionModuleData, "plane2", plane2, &u::PPtr::kFields),
    SER_STRUCT(CollisionModuleData, "plane3", plane3, &u::PPtr::kFields),
    SER_STRUCT(CollisionModuleData, "plane4", plane4, &u::PPtr::kFields),
    SER_STRUCT(CollisionModuleData, "plane5", plane5, &u::PPtr::kFields),
    SER_STRUCT(CollisionModuleData, "m_Dampen", dampen, &kMinMaxCurveTable),
    SER_STRUCT(CollisionModuleData, "m_Bounce", bounce, &kMinMaxCurveTable),
    SER_STRUCT(CollisionModuleData, "m_EnergyLossOnCollision", lifetime_loss, &kMinMaxCurveTable),
    SER_FLD(CollisionModuleData, "minKillSpeed", F32, min_kill_speed),
    SER_FLD(CollisionModuleData, "maxKillSpeed", F32, max_kill_speed),
    SER_FLD(CollisionModuleData, "radiusScale", F32, radius_scale),
    SER_FLD(CollisionModuleData, "collidesWith.m_Bits", U32, collides_with),
    SER_FLD(CollisionModuleData, "maxCollisionShapes", I32, max_collision_shapes),
    SER_FLD(CollisionModuleData, "quality", I32, quality),
    SER_FLD(CollisionModuleData, "voxelSize", F32, voxel_size),
    SER_FLD(CollisionModuleData, "collisionMessages", Bool, send_collision_messages),
    SER_FLD(CollisionModuleData, "collidesWithDynamic", Bool, enable_dynamic_colliders),
    SER_FLD(CollisionModuleData, "interiorCollisions", Bool, interior_collisions),
};
SER_TABLE(kCollisionModuleTable, "CollisionModule", kCollisionModuleFields);

struct TriggerModuleData {
    bool enabled = false;
    int32_t inside = 0;
    int32_t outside = 0;
    int32_t enter = 0;
    int32_t exit = 0;
    int32_t collider_query_mode = 0;
    float radius_scale = 1.0f;
    std::vector<u::PPtr> primitives;
    u::PPtr shape0, shape1, shape2, shape3, shape4, shape5;
};
const ser::Field kTriggerModuleFields[] = {
    SER_FLD(TriggerModuleData, "enabled", Bool, enabled),
    SER_FLD(TriggerModuleData, "inside", I32, inside),
    SER_FLD(TriggerModuleData, "outside", I32, outside),
    SER_FLD(TriggerModuleData, "enter", I32, enter),
    SER_FLD(TriggerModuleData, "exit", I32, exit),
    SER_FLD(TriggerModuleData, "colliderQueryMode", I32, collider_query_mode),
    SER_FLD(TriggerModuleData, "radiusScale", F32, radius_scale),
    SER_ARRAY(TriggerModuleData, "primitives", primitives, &kPPtrVecOps),
    SER_STRUCT(TriggerModuleData, "collisionShape0", shape0, &u::PPtr::kFields),
    SER_STRUCT(TriggerModuleData, "collisionShape1", shape1, &u::PPtr::kFields),
    SER_STRUCT(TriggerModuleData, "collisionShape2", shape2, &u::PPtr::kFields),
    SER_STRUCT(TriggerModuleData, "collisionShape3", shape3, &u::PPtr::kFields),
    SER_STRUCT(TriggerModuleData, "collisionShape4", shape4, &u::PPtr::kFields),
    SER_STRUCT(TriggerModuleData, "collisionShape5", shape5, &u::PPtr::kFields),
};
SER_TABLE(kTriggerModuleTable, "TriggerModule", kTriggerModuleFields);

struct ParticleSystemData {
    u::PPtr game_object;
    float duration = 5;
    float simulation_speed = 1;
    int32_t stop_action = 0;
    int32_t culling_mode = 0;
    int32_t emitter_velocity_mode = 1;
    bool looping = true;
    bool prewarm = false;
    bool play_on_awake = true;
    bool use_unscaled_time = false;
    bool auto_random_seed = true;
    MinMaxCurveData start_delay{0.0f};
    int32_t simulation_space = 0;
    u::PPtr custom_space;
    int32_t scaling_mode = 1;
    int32_t random_seed = 0;
    InitialModuleData initial;
    EmissionModuleData emission;
    ShapeModuleData shape;
    VelocityModuleData velocity;
    ClampVelocityModuleData clamp_velocity;
    ForceModuleData force;
    InheritVelocityModuleData inherit_velocity;
    ColorModuleData color;
    ColorBySpeedModuleData color_by_speed;
    SizeModuleData size;
    SizeBySpeedModuleData size_by_speed;
    RotationModuleData rotation;
    RotationBySpeedModuleData rotation_by_speed;
    NoiseModuleData noise;
    UVModuleData uv;
    SubModuleData sub;
    CollisionModuleData collision;
    TriggerModuleData trigger;
    TrailModuleData trail;
};
const ser::Field kParticleSystemFields[] = {
    SER_STRUCT(ParticleSystemData, "m_GameObject", game_object, &u::PPtr::kFields),
    SER_FLD(ParticleSystemData, "lengthInSec", F32, duration),
    SER_FLD(ParticleSystemData, "simulationSpeed", F32, simulation_speed),
    SER_FLD(ParticleSystemData, "stopAction", I32, stop_action),
    SER_FLD(ParticleSystemData, "cullingMode", I32, culling_mode),
    SER_FLD(ParticleSystemData, "emitterVelocityMode", I32, emitter_velocity_mode),
    SER_FLD(ParticleSystemData, "looping", Bool, looping),
    SER_FLD(ParticleSystemData, "prewarm", Bool, prewarm),
    SER_FLD(ParticleSystemData, "playOnAwake", Bool, play_on_awake),
    SER_FLD(ParticleSystemData, "useUnscaledTime", Bool, use_unscaled_time),
    SER_FLD(ParticleSystemData, "autoRandomSeed", Bool, auto_random_seed),
    SER_STRUCT(ParticleSystemData, "startDelay", start_delay, &kMinMaxCurveTable),
    SER_FLD(ParticleSystemData, "moveWithTransform", I32, simulation_space),
    SER_STRUCT(ParticleSystemData, "moveWithCustomTransform", custom_space, &u::PPtr::kFields),
    SER_FLD(ParticleSystemData, "scalingMode", I32, scaling_mode),
    SER_FLD(ParticleSystemData, "randomSeed", I32, random_seed),
    SER_STRUCT(ParticleSystemData, "InitialModule", initial, &kInitialModuleTable),
    SER_STRUCT(ParticleSystemData, "EmissionModule", emission, &kEmissionModuleTable),
    SER_STRUCT(ParticleSystemData, "ShapeModule", shape, &kShapeModuleTable),
    SER_STRUCT(ParticleSystemData, "VelocityModule", velocity, &kVelocityModuleTable),
    SER_STRUCT(ParticleSystemData, "ClampVelocityModule", clamp_velocity, &kClampVelocityModuleTable),
    SER_STRUCT(ParticleSystemData, "ForceModule", force, &kForceModuleTable),
    SER_STRUCT(ParticleSystemData, "InheritVelocityModule", inherit_velocity, &kInheritVelocityModuleTable),
    SER_STRUCT(ParticleSystemData, "ColorModule", color, &kColorModuleTable),
    SER_STRUCT(ParticleSystemData, "ColorBySpeedModule", color_by_speed, &kColorBySpeedModuleTable),
    SER_STRUCT(ParticleSystemData, "SizeModule", size, &kSizeModuleTable),
    SER_STRUCT(ParticleSystemData, "SizeBySpeedModule", size_by_speed, &kSizeBySpeedModuleTable),
    SER_STRUCT(ParticleSystemData, "RotationModule", rotation, &kRotationModuleTable),
    SER_STRUCT(ParticleSystemData, "RotationBySpeedModule", rotation_by_speed, &kRotationBySpeedModuleTable),
    SER_STRUCT(ParticleSystemData, "NoiseModule", noise, &kNoiseModuleTable),
    SER_STRUCT(ParticleSystemData, "UVModule", uv, &kUVModuleTable),
    SER_STRUCT(ParticleSystemData, "SubModule", sub, &kSubModuleTable),
    SER_STRUCT(ParticleSystemData, "CollisionModule", collision, &kCollisionModuleTable),
    SER_STRUCT(ParticleSystemData, "TriggerModule", trigger, &kTriggerModuleTable),
    SER_STRUCT(ParticleSystemData, "TrailModule", trail, &kTrailModuleTable),
};
SER_TABLE(kParticleSystemTable, "ParticleSystem", kParticleSystemFields);

struct ParticleRendererData {
    u::PPtr game_object;
    bool enabled = true;
    int32_t cast_shadows = 1;
    bool receive_shadows = true;
    uint32_t rendering_layer_mask = 1;
    int32_t renderer_priority = 0;
    int32_t sorting_layer_id = 0;
    int32_t sorting_order = 0;
    int32_t mask_interaction = 0;
    std::vector<u::PPtr> materials;
    int32_t render_mode = 0;
    int32_t sort_mode = 0;
    int32_t render_alignment = 0;
    float min_particle_size = 0;
    float max_particle_size = 0.5f;
    float camera_velocity_scale = 0;
    float velocity_scale = 0;
    float length_scale = 2;
    float sorting_fudge = 0;
    float normal_direction = 1;
    float shadow_bias = 0;
    u::Vector3 pivot{0, 0, 0};
    u::Vector3 flip{0, 0, 0};
    bool allow_roll = true;
    bool freeform_stretching = false;
    bool rotate_with_stretch_direction = true;
    bool enable_gpu_instancing = true;
    bool apply_active_color_space = true;
    u::PPtr mesh;
};
const ser::Field kParticleRendererFields[] = {
    SER_STRUCT(ParticleRendererData, "m_GameObject", game_object, &u::PPtr::kFields),
    SER_FLD(ParticleRendererData, "m_Enabled", Bool, enabled),
    SER_FLD(ParticleRendererData, "m_CastShadows", I32, cast_shadows),
    SER_FLD(ParticleRendererData, "m_ReceiveShadows", Bool, receive_shadows),
    SER_FLD(ParticleRendererData, "m_RenderingLayerMask", U32, rendering_layer_mask),
    SER_FLD(ParticleRendererData, "m_RendererPriority", I32, renderer_priority),
    SER_FLD(ParticleRendererData, "m_SortingLayerID", I32, sorting_layer_id),
    SER_FLD(ParticleRendererData, "m_SortingOrder", I32, sorting_order),
    SER_FLD(ParticleRendererData, "m_MaskInteraction", I32, mask_interaction),
    SER_ARRAY(ParticleRendererData, "m_Materials", materials, &kPPtrVecOps),
    SER_FLD(ParticleRendererData, "m_RenderMode", I32, render_mode),
    SER_FLD(ParticleRendererData, "m_SortMode", I32, sort_mode),
    SER_FLD(ParticleRendererData, "m_RenderAlignment", I32, render_alignment),
    SER_FLD(ParticleRendererData, "m_MinParticleSize", F32, min_particle_size),
    SER_FLD(ParticleRendererData, "m_MaxParticleSize", F32, max_particle_size),
    SER_FLD(ParticleRendererData, "m_CameraVelocityScale", F32, camera_velocity_scale),
    SER_FLD(ParticleRendererData, "m_VelocityScale", F32, velocity_scale),
    SER_FLD(ParticleRendererData, "m_LengthScale", F32, length_scale),
    SER_FLD(ParticleRendererData, "m_SortingFudge", F32, sorting_fudge),
    SER_FLD(ParticleRendererData, "m_NormalDirection", F32, normal_direction),
    SER_FLD(ParticleRendererData, "m_ShadowBias", F32, shadow_bias),
    SER_STRUCT(ParticleRendererData, "m_Pivot", pivot, &u::Vector3::kFields),
    SER_STRUCT(ParticleRendererData, "m_Flip", flip, &u::Vector3::kFields),
    SER_FLD(ParticleRendererData, "m_AllowRoll", Bool, allow_roll),
    SER_FLD(ParticleRendererData, "m_FreeformStretching", Bool, freeform_stretching),
    SER_FLD(ParticleRendererData, "m_RotateWithStretchDirection", Bool, rotate_with_stretch_direction),
    SER_FLD(ParticleRendererData, "m_EnableGPUInstancing", Bool, enable_gpu_instancing),
    SER_FLD(ParticleRendererData, "m_ApplyActiveColorSpace", Bool, apply_active_color_space),
    SER_STRUCT(ParticleRendererData, "m_Mesh", mesh, &u::PPtr::kFields),
};
SER_TABLE(kParticleRendererTable, "ParticleSystemRenderer", kParticleRendererFields);

#undef SER_TABLE
#undef SER_ARRAY
#undef SER_STRUCT
#undef SER_FLD

int32_t load_object_id(ser::ObjectHandle h, const u::PPtr& ptr) {
    if (ptr.null()) return 0;
    Object* o = assets::load(h.file, ptr);
    return o ? o->instance_id : 0;
}

void apply_curve(const AnimCurveData& src, Curve& out) {
    if (src.keys.empty()) return;
    std::vector<NativeKeyframe> k;
    k.reserve(src.keys.size());
    for (const KeyframeData& kv : src.keys) {
        NativeKeyframe kf;
        kf.time = kv.time;
        kf.value = kv.value;
        kf.in_tangent = kv.in_slope;
        kf.out_tangent = kv.out_slope;
        kf.weighted_mode = kv.weighted_mode;
        kf.in_weight = kv.in_weight;
        kf.out_weight = kv.out_weight;
        k.push_back(kf);
    }
    out.set_keys(std::move(k));
}

void apply_min_max(const MinMaxCurveData& src, MinMaxCurve& out) {
    out.mode = uint8_t(src.mode);
    out.scalar = src.scalar;
    out.min_scalar = src.min_scalar;
    if (out.mode == kCurve || out.mode == kTwoCurves) {
        apply_curve(src.max_curve, out.edit_max_curve());
        if (out.mode == kTwoCurves) apply_curve(src.min_curve, out.edit_min_curve());
    } else {
        out.curves.reset();
    }
}

void apply_gradient(const GradientData& src, Gradient& g) {
    if (!src.present()) return;
    g.mode = uint8_t(src.mode >= 0 ? src.mode : 0);
    g.color_count = uint8_t(std::min(8, std::max(1, src.color_count >= 0 ? src.color_count : 2)));
    g.alpha_count = uint8_t(std::min(8, std::max(1, src.alpha_count >= 0 ? src.alpha_count : 2)));
    const ColorData* keys[8] = {&src.key0, &src.key1, &src.key2, &src.key3,
                                &src.key4, &src.key5, &src.key6, &src.key7};
    const uint32_t ctimes[8] = {src.ctime0, src.ctime1, src.ctime2, src.ctime3,
                                src.ctime4, src.ctime5, src.ctime6, src.ctime7};
    const uint32_t atimes[8] = {src.atime0, src.atime1, src.atime2, src.atime3,
                                src.atime4, src.atime5, src.atime6, src.atime7};
    for (int i = 0; i < 8; i++) {
        const Color c = to_color(*keys[i]);
        g.colors[i] = {c.r, c.g, c.b, 1};
        g.alphas[i] = c.a;
        g.color_times[i] = float(ctimes[i]) / 65535.0f;
        g.alpha_times[i] = float(atimes[i]) / 65535.0f;
    }
}

void apply_min_max_gradient(const MinMaxGradientData& src, MinMaxGradient& out) {
    out.mode = uint8_t(src.mode);
    out.min_color = to_color(src.min_color);
    out.max_color = to_color(src.max_color);
    if (out.mode == kGradient || out.mode == kTwoGradients || out.mode == kRandomColor) {
        apply_gradient(src.max_gradient, out.edit_max_gradient());
        if (out.mode == kTwoGradients) apply_gradient(src.min_gradient, out.edit_min_gradient());
    } else {
        out.gradients.reset();
    }
}

void apply_multi_mode(const MultiModeData& src, float legacy, MultiModeValue& out) {
    if (!std::isnan(legacy)) {
        out.value = legacy;
        return;
    }
    out.value = src.value;
    out.mode = src.mode;
    out.spread = src.spread;
    apply_min_max(src.speed, out.speed);
}

void apply_config(ser::ObjectHandle h, const ParticleSystemData& d, SystemConfig& c) {
    MainModule& m = c.main;
    m.duration = d.duration;
    m.simulation_speed = d.simulation_speed;
    m.stop_action = d.stop_action;
    m.culling_mode = d.culling_mode;
    m.emitter_velocity_mode = d.emitter_velocity_mode;
    m.looping = d.looping;
    m.prewarm = d.prewarm;
    m.play_on_awake = d.play_on_awake;
    m.use_unscaled_time = d.use_unscaled_time;
    m.auto_random_seed = d.auto_random_seed;
    apply_min_max(d.start_delay, m.start_delay);
    m.simulation_space = d.simulation_space;
    m.custom_space_id = load_object_id(h, d.custom_space);
    m.scaling_mode = d.scaling_mode;
    m.random_seed = uint32_t(d.random_seed);

    const InitialModuleData& init = d.initial;
    apply_min_max(init.start_lifetime, m.start_lifetime);
    apply_min_max(init.start_speed, m.start_speed);
    apply_min_max_gradient(init.start_color, m.start_color);
    apply_min_max(init.start_size, m.start_size);
    apply_min_max(init.start_size_y, m.start_size_y);
    apply_min_max(init.start_size_z, m.start_size_z);
    apply_min_max(init.start_rotation_x, m.start_rotation_x);
    apply_min_max(init.start_rotation_y, m.start_rotation_y);
    apply_min_max(init.start_rotation, m.start_rotation);
    m.flip_rotation = init.flip_rotation;
    m.max_particles = std::max(0, init.max_particles);
    m.custom_emitter_velocity = {init.custom_emitter_velocity.x, init.custom_emitter_velocity.y,
                                 init.custom_emitter_velocity.z};
    m.size3d = init.size3d;
    m.rotation3d = init.rotation3d;
    apply_min_max(init.gravity_modifier, m.gravity_modifier);

    const EmissionModuleData& em = d.emission;
    c.emission.enabled = em.enabled;
    apply_min_max(em.rate_over_time, c.emission.rate_over_time);
    apply_min_max(em.rate_over_distance, c.emission.rate_over_distance);
    if (!em.bursts.empty()) {
        const int32_t avail = int32_t(em.bursts.size());
        const int32_t count = em.burst_count >= 0 ? std::min(em.burst_count, avail) : avail;
        c.emission.bursts.reserve(size_t(count));
        for (int32_t i = 0; i < count; i++) {
            const BurstData& b = em.bursts[size_t(i)];
            Burst bu;
            bu.time = b.time;
            apply_min_max(b.count, bu.count);
            bu.cycles = b.cycles;
            bu.interval = b.interval;
            bu.probability = b.probability;
            c.emission.bursts.push_back(std::move(bu));
        }
    }

    const ShapeModuleData& sh = d.shape;
    ShapeModule& s = c.shape;
    s.enabled = sh.enabled;
    s.type = sh.type;
    s.angle = sh.angle;
    s.length = sh.length;
    s.box_thickness = {sh.box_thickness.x, sh.box_thickness.y, sh.box_thickness.z};
    s.radius_thickness = sh.radius_thickness;
    s.donut_radius = sh.donut_radius;
    s.position = {sh.position.x, sh.position.y, sh.position.z};
    s.rotation = {sh.rotation.x, sh.rotation.y, sh.rotation.z};
    s.scale = {sh.scale.x, sh.scale.y, sh.scale.z};
    s.radius.value = 1;
    apply_multi_mode(sh.radius, sh.radius_legacy, s.radius);
    s.arc.value = 360;
    apply_multi_mode(sh.arc, sh.arc_legacy, s.arc);
    s.random_direction = sh.random_direction;
    s.spherical_direction = sh.spherical_direction;
    s.random_position = sh.random_position;
    s.align_to_direction = sh.align_to_direction;
    s.mesh_shape_type = sh.mesh_shape_type_alt >= 0 ? sh.mesh_shape_type_alt : sh.placement_mode;
    s.mesh_material_index = sh.mesh_material_index;
    s.mesh_normal_offset = sh.mesh_normal_offset;
    s.use_mesh_material_index = sh.use_mesh_material_index;
    s.use_mesh_colors = sh.use_mesh_colors;
    if (!std::isnan(sh.mesh_scale_legacy) &&
        (s.type == kMesh || s.type == kMeshRenderer || s.type == kSkinnedMeshRenderer)) {
        s.scale = {sh.mesh_scale_legacy, sh.mesh_scale_legacy, sh.mesh_scale_legacy};
    }
    if (s.type == kMesh) {
        s.mesh_id = load_object_id(h, sh.mesh);
    } else if (s.type == kMeshRenderer) {
        s.mesh_renderer_id = load_object_id(h, sh.mesh_renderer);
    } else if (s.type == kSkinnedMeshRenderer) {
        s.skinned_mesh_renderer_id = load_object_id(h, sh.skinned_mesh_renderer);
    } else if (s.enabled && (s.type == kSprite || s.type == kSpriteRenderer)) {
        s.sprite_id = load_object_id(h, sh.sprite);
        s.sprite_renderer_id = load_object_id(h, sh.sprite_renderer);
    }

    if (d.velocity.enabled) {
        VelocityModule& vm = c.velocity.ensure();
        vm.enabled = true;
        apply_min_max(d.velocity.x, vm.x);
        apply_min_max(d.velocity.y, vm.y);
        apply_min_max(d.velocity.z, vm.z);
        apply_min_max(d.velocity.orbital_x, vm.orbital_x);
        apply_min_max(d.velocity.orbital_y, vm.orbital_y);
        apply_min_max(d.velocity.orbital_z, vm.orbital_z);
        apply_min_max(d.velocity.offset_x, vm.offset_x);
        apply_min_max(d.velocity.offset_y, vm.offset_y);
        apply_min_max(d.velocity.offset_z, vm.offset_z);
        apply_min_max(d.velocity.radial, vm.radial);
        apply_min_max(d.velocity.speed_modifier, vm.speed_modifier);
        vm.world_space = d.velocity.world_space;
    }

    if (d.clamp_velocity.enabled) {
        LimitVelocityModule& lm = c.limit_velocity.ensure();
        lm.enabled = true;
        apply_min_max(d.clamp_velocity.x, lm.x);
        apply_min_max(d.clamp_velocity.y, lm.y);
        apply_min_max(d.clamp_velocity.z, lm.z);
        apply_min_max(d.clamp_velocity.magnitude, lm.magnitude);
        apply_min_max(d.clamp_velocity.drag, lm.drag);
        lm.separate_axes = d.clamp_velocity.separate_axes;
        lm.world_space = d.clamp_velocity.world_space;
        lm.dampen = d.clamp_velocity.dampen;
        lm.multiply_drag_by_size = d.clamp_velocity.multiply_drag_by_size;
        lm.multiply_drag_by_velocity = d.clamp_velocity.multiply_drag_by_velocity;
    }

    if (d.force.enabled) {
        ForceModule& fm = c.force.ensure();
        fm.enabled = true;
        apply_min_max(d.force.x, fm.x);
        apply_min_max(d.force.y, fm.y);
        apply_min_max(d.force.z, fm.z);
        fm.world_space = d.force.world_space;
        fm.randomize_per_frame = d.force.randomize_per_frame;
    }

    if (d.inherit_velocity.enabled) {
        InheritVelocityModule& im = c.inherit_velocity.ensure();
        im.enabled = true;
        im.mode = d.inherit_velocity.mode;
        apply_min_max(d.inherit_velocity.curve, im.curve);
    }

    if (d.color.enabled) {
        ColorModule& cm = c.color.ensure();
        cm.enabled = true;
        apply_min_max_gradient(d.color.gradient, cm.gradient);
    }
    if (d.color_by_speed.enabled) {
        ColorBySpeedModule& cm = c.color_by_speed.ensure();
        cm.enabled = true;
        apply_min_max_gradient(d.color_by_speed.gradient, cm.gradient);
        cm.range = {d.color_by_speed.range.x, d.color_by_speed.range.y};
    }

    if (d.size.enabled) {
        SizeModule& sm = c.size.ensure();
        sm.enabled = true;
        apply_min_max(d.size.x, sm.x);
        apply_min_max(d.size.y, sm.y);
        apply_min_max(d.size.z, sm.z);
        sm.separate_axes = d.size.separate_axes;
    }
    if (d.size_by_speed.enabled) {
        SizeBySpeedModule& sm = c.size_by_speed.ensure();
        sm.enabled = true;
        apply_min_max(d.size_by_speed.x, sm.x);
        apply_min_max(d.size_by_speed.y, sm.y);
        apply_min_max(d.size_by_speed.z, sm.z);
        sm.separate_axes = d.size_by_speed.separate_axes;
        sm.range = {d.size_by_speed.range.x, d.size_by_speed.range.y};
    }

    if (d.rotation.enabled) {
        RotationModule& rm = c.rotation.ensure();
        rm.enabled = true;
        apply_min_max(d.rotation.x, rm.x);
        apply_min_max(d.rotation.y, rm.y);
        apply_min_max(d.rotation.z, rm.z);
        rm.separate_axes = d.rotation.separate_axes;
    }
    if (d.rotation_by_speed.enabled) {
        RotationBySpeedModule& rm = c.rotation_by_speed.ensure();
        rm.enabled = true;
        apply_min_max(d.rotation_by_speed.x, rm.x);
        apply_min_max(d.rotation_by_speed.y, rm.y);
        apply_min_max(d.rotation_by_speed.z, rm.z);
        rm.separate_axes = d.rotation_by_speed.separate_axes;
        rm.range = {d.rotation_by_speed.range.x, d.rotation_by_speed.range.y};
    }

    if (d.noise.enabled) {
        NoiseModule& nm = c.noise.ensure();
        nm.enabled = true;
        apply_min_max(d.noise.strength, nm.strength);
        apply_min_max(d.noise.strength_y, nm.strength_y);
        apply_min_max(d.noise.strength_z, nm.strength_z);
        nm.separate_axes = d.noise.separate_axes;
        nm.frequency = d.noise.frequency;
        nm.damping = d.noise.damping;
        nm.octaves = d.noise.octaves;
        nm.octave_multiplier = d.noise.octave_multiplier;
        nm.octave_scale = d.noise.octave_scale;
        apply_min_max(d.noise.scroll_speed, nm.scroll_speed);
        apply_min_max(d.noise.position_amount, nm.position_amount);
        apply_min_max(d.noise.rotation_amount, nm.rotation_amount);
        apply_min_max(d.noise.size_amount, nm.size_amount);
    }

    if (d.uv.enabled) {
        TextureSheetModule& ts = c.texture_sheet.ensure();
        ts.enabled = true;
        ts.mode = d.uv.mode;
        ts.time_mode = d.uv.time_mode;
        ts.fps = d.uv.fps;
        apply_min_max(d.uv.frame_over_time, ts.frame_over_time);
        apply_min_max(d.uv.start_frame, ts.start_frame);
        ts.speed_range = {d.uv.speed_range.x, d.uv.speed_range.y};
        ts.tiles_x = d.uv.tiles_x;
        ts.tiles_y = d.uv.tiles_y;
        ts.animation_type = d.uv.animation_type;
        ts.row_index = d.uv.row_index;
        ts.cycles = d.uv.cycles > 0.0f ? d.uv.cycles : 1.0f;
        ts.row_mode = d.uv.row_mode >= 0 ? d.uv.row_mode : (d.uv.random_row ? 1 : 0);
        ts.flip_u = d.uv.flip_u;
        ts.flip_v = d.uv.flip_v;
        if (ts.mode == 1) {
            for (const SpriteDataEntry& e : d.uv.sprites) {
                const int32_t id = load_object_id(h, e.sprite);
                if (id) ts.sprite_ids.push_back(id);
            }
        }
    }

    if (d.sub.enabled) {
        SubEmittersModule& sm = c.sub_emitters.ensure();
        sm.enabled = true;
        for (const SubEmitterEntry& e : d.sub.sub_emitters) {
            SubEmitter se;
            se.system_id = load_object_id(h, e.emitter);
            se.type = e.type;
            se.properties = e.properties;
            se.probability = e.probability;
            if (se.system_id) sm.emitters.push_back(se);
        }
    }

    auto curve_non_default = [](const MinMaxCurveData& cv, float def_val) {
        return cv.mode != kConstant || cv.scalar != def_val;
    };

    const CollisionModuleData& col = d.collision;
    const u::PPtr legacy_planes[6] = {col.plane0, col.plane1, col.plane2, col.plane3, col.plane4, col.plane5};
    int last_legacy_plane = -1;
    if (col.planes.empty()) {
        for (int i = 0; i < 6; ++i) {
            if (!legacy_planes[i].null()) last_legacy_plane = i;
        }
    }
    if (col.enabled || col.type != 0 || col.mode != 0 || col.collider_force != 0.0f ||
        col.multiply_collider_force_by_particle_size || col.multiply_collider_force_by_particle_speed ||
        col.multiply_collider_force_by_collision_angle || curve_non_default(col.dampen, 0.0f) ||
        curve_non_default(col.bounce, 1.0f) || curve_non_default(col.lifetime_loss, 0.0f) ||
        col.min_kill_speed != 0.0f || col.max_kill_speed != 10000.0f || col.radius_scale != 1.0f ||
        col.collides_with != 0xffffffffu || col.max_collision_shapes != 256 || col.quality != 0 ||
        col.voxel_size != 0.5f || col.send_collision_messages || !col.enable_dynamic_colliders ||
        col.interior_collisions || !col.planes.empty() || last_legacy_plane >= 0) {
        CollisionModule& cm = c.collision.ensure();
        cm.enabled = col.enabled;
        cm.type = col.type;
        cm.mode = col.mode;
        cm.collider_force = col.collider_force;
        cm.multiply_collider_force_by_particle_size = col.multiply_collider_force_by_particle_size;
        cm.multiply_collider_force_by_particle_speed = col.multiply_collider_force_by_particle_speed;
        cm.multiply_collider_force_by_collision_angle = col.multiply_collider_force_by_collision_angle;
        apply_min_max(col.dampen, cm.dampen);
        apply_min_max(col.bounce, cm.bounce);
        apply_min_max(col.lifetime_loss, cm.lifetime_loss);
        cm.min_kill_speed = col.min_kill_speed;
        cm.max_kill_speed = col.max_kill_speed;
        cm.radius_scale = col.radius_scale;
        cm.collides_with = col.collides_with;
        cm.max_collision_shapes = col.max_collision_shapes;
        cm.quality = col.quality;
        cm.voxel_size = col.voxel_size;
        cm.send_collision_messages = col.send_collision_messages;
        cm.enable_dynamic_colliders = col.enable_dynamic_colliders;
        cm.interior_collisions = col.interior_collisions;
        if (!col.planes.empty()) {
            cm.plane_ids.reserve(col.planes.size());
            for (const u::PPtr& p : col.planes) cm.plane_ids.push_back(load_object_id(h, p));
        } else if (last_legacy_plane >= 0) {
            cm.plane_ids.reserve(size_t(last_legacy_plane + 1));
            for (int i = 0; i <= last_legacy_plane; ++i) cm.plane_ids.push_back(load_object_id(h, legacy_planes[i]));
        }
    }

    const TriggerModuleData& trig = d.trigger;
    const u::PPtr legacy_shapes[6] = {trig.shape0, trig.shape1, trig.shape2, trig.shape3, trig.shape4, trig.shape5};
    int last_legacy_shape = -1;
    if (trig.primitives.empty()) {
        for (int i = 0; i < 6; ++i) {
            if (!legacy_shapes[i].null()) last_legacy_shape = i;
        }
    }
    if (trig.enabled || trig.inside != 0 || trig.outside != 0 || trig.enter != 0 || trig.exit != 0 ||
        trig.collider_query_mode != 0 || trig.radius_scale != 1.0f || !trig.primitives.empty() ||
        last_legacy_shape >= 0) {
        TriggerModule& tm = c.trigger.ensure();
        tm.enabled = trig.enabled;
        tm.inside = trig.inside;
        tm.outside = trig.outside;
        tm.enter = trig.enter;
        tm.exit = trig.exit;
        tm.collider_query_mode = trig.collider_query_mode;
        tm.radius_scale = trig.radius_scale;
        if (!trig.primitives.empty()) {
            tm.collider_ids.reserve(trig.primitives.size());
            for (const u::PPtr& p : trig.primitives) tm.collider_ids.push_back(load_object_id(h, p));
        } else if (last_legacy_shape >= 0) {
            tm.collider_ids.reserve(size_t(last_legacy_shape + 1));
            for (int i = 0; i <= last_legacy_shape; ++i) tm.collider_ids.push_back(load_object_id(h, legacy_shapes[i]));
        }
    }

    c.trails_enabled = d.trail.enabled;
}

Object* load_system(ser::ObjectHandle h) {
    auto d = std::make_unique<ParticleSystemData>();
    if (!assets::db().load_into(h, kParticleSystemTable, d.get())) return nullptr;
    auto* ps = new ParticleSystem();
    ps->managed_class = assets::engine_class(int32_t(ClassID::ParticleSystem));
    // Adopted before reading PPtrs: a sub-emitter or custom space may point back here.
    assets::adopt(h, ps);
    const u::PPtr go_ptr = d->game_object;
    apply_config(h, *d, ps->edit());
    d.reset();
    assets::attach_game_object(h, go_ptr);
    return ps;
}

Object* load_renderer(ser::ObjectHandle h) {
    ParticleRendererData d;
    if (!assets::db().load_into(h, kParticleRendererTable, &d)) return nullptr;
    auto* pr = new ParticleSystemRenderer();
    pr->managed_class = assets::engine_class(int32_t(ClassID::ParticleSystemRenderer));
    assets::adopt(h, pr);
    pr->enabled = d.enabled;
    pr->shadow_casting_mode = d.cast_shadows;
    pr->receive_shadows = d.receive_shadows;
    pr->rendering_layer_mask = d.rendering_layer_mask;
    pr->renderer_priority = d.renderer_priority;
    pr->sorting_layer_id = d.sorting_layer_id;
    pr->sorting_order = d.sorting_order;
    pr->mask_interaction = d.mask_interaction;
    for (const u::PPtr& mp : d.materials) {
        pr->push_shared_material(fast_object_cast<render::Material>(assets::load(h.file, mp)));
    }
    assets::attach_game_object(h, d.game_object);
    pr->render_mode = d.render_mode;
    pr->sort_mode = d.sort_mode;
    pr->render_alignment = d.render_alignment;
    pr->min_particle_size = d.min_particle_size;
    pr->max_particle_size = d.max_particle_size;
    pr->camera_velocity_scale = d.camera_velocity_scale;
    pr->velocity_scale = d.velocity_scale;
    pr->length_scale = d.length_scale;
    pr->sorting_fudge = d.sorting_fudge;
    pr->normal_direction = d.normal_direction;
    pr->shadow_bias = d.shadow_bias;
    pr->pivot = {d.pivot.x, d.pivot.y, d.pivot.z};
    pr->flip = {d.flip.x, d.flip.y, d.flip.z};
    pr->allow_roll = d.allow_roll;
    pr->freeform_stretching = d.freeform_stretching;
    pr->rotate_with_stretch_direction = d.rotate_with_stretch_direction;
    pr->enable_gpu_instancing = d.enable_gpu_instancing;
    pr->apply_active_color_space = d.apply_active_color_space;
    // The mesh is loaded for Mesh mode only: billboard renderers often keep a mesh reference they never draw (the
    // editor's default), and loading it would cost memory for nothing. A script that switches the mode sets the mesh.
    if (d.render_mode == 4) pr->mesh_id = load_object_id(h, d.mesh);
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
    if (render::Material* def = render::default_sprite_material()) pr->push_shared_material(def);
    return pr;
}

void on_system_added(Component* c) {
    if (!c || !c->game_object || c->game_object->destroyed || c->game_object->destroying) return;
    GameObject* go = c->game_object;
    for (Component* existing : go->components)
        if (existing && !existing->is_destroyed() && existing->class_id == ClassID::ParticleSystemRenderer) return;
    // Unity's AddComponent<ParticleSystem>() natively creates a paired ParticleSystemRenderer even though
    // ParticleSystem only declares [RequireComponent(typeof(Transform))] in managed metadata.
    // assets::engine_class falls back to managed::classes.object when a type is stripped, so check explicitly.
    Il2CppClass* pr_cls = assets::engine_class(int32_t(ClassID::ParticleSystemRenderer));
    if (!pr_cls || pr_cls == managed::classes.object || !player::add_component(go, pr_cls)) {
        Component* pr = make_renderer();
        if (Il2CppClass* r_cls = assets::engine_class(int32_t(ClassID::Renderer));
            r_cls && r_cls != managed::classes.object)
            pr->managed_class = r_cls;
        go->add_component(pr);
    }
}

const bool g_registered = [] {
    assets::register_factory(ClassID::ParticleSystem, load_system);
    assets::register_factory(ClassID::ParticleSystemRenderer, load_renderer);
    player::register_component_maker("UnityEngine.ParticleSystem", make_system, clone_component, on_system_added);
    player::register_component_maker("UnityEngine.ParticleSystemRenderer", make_renderer, clone_component);
    return true;
}();

}  // namespace

Component* clone_component(const Component* src) {
    if (!src) return nullptr;
    if (auto* s = fast_object_cast<ParticleSystem>(src)) {
        auto* d = new ParticleSystem();
        d->config = s->config;  // shared until either is written (edit())
        return d;
    }
    if (auto* s = fast_object_cast<ParticleSystemRenderer>(src)) {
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

void remap_references(ParticleSystem* ps, int32_t (*remap)(int32_t, void*), void* ctx) {
    if (!ps || !remap) return;
    auto mapped = [&](int32_t id) { return id ? remap(id, ctx) : 0; };
    const SystemConfig& c = ps->cfg();
    bool changed = mapped(c.main.custom_space_id) != c.main.custom_space_id ||
                   mapped(c.shape.sprite_renderer_id) != c.shape.sprite_renderer_id ||
                   mapped(c.shape.mesh_renderer_id) != c.shape.mesh_renderer_id ||
                   mapped(c.shape.skinned_mesh_renderer_id) != c.shape.skinned_mesh_renderer_id;
    if (c.sub_emitters)
        for (const SubEmitter& e : c.sub_emitters.raw()->emitters) changed = changed || mapped(e.system_id) != e.system_id;
    if (c.collision)
        for (int32_t id : c.collision.raw()->plane_ids) changed = changed || mapped(id) != id;
    if (c.trigger)
        for (int32_t id : c.trigger.raw()->collider_ids) changed = changed || mapped(id) != id;
    if (!changed) return;
    SystemConfig& w = ps->edit();
    w.main.custom_space_id = mapped(w.main.custom_space_id);
    w.shape.sprite_renderer_id = mapped(w.shape.sprite_renderer_id);
    w.shape.mesh_renderer_id = mapped(w.shape.mesh_renderer_id);
    w.shape.skinned_mesh_renderer_id = mapped(w.shape.skinned_mesh_renderer_id);
    if (w.sub_emitters)
        for (SubEmitter& e : w.sub_emitters.ensure().emitters) e.system_id = mapped(e.system_id);
    if (w.collision)
        for (int32_t& id : w.collision.ensure().plane_ids) id = mapped(id);
    if (w.trigger)
        for (int32_t& id : w.trigger.ensure().collider_ids) id = mapped(id);
}

void remap_references(ParticleSystem* ps, const std::unordered_map<int32_t, int32_t>& ids) {
    remap_references(
        ps,
        [](int32_t id, void* ctx) -> int32_t {
            const auto& map = *static_cast<const std::unordered_map<int32_t, int32_t>*>(ctx);
            auto it = map.find(id);
            return it != map.end() ? it->second : id;
        },
        const_cast<std::unordered_map<int32_t, int32_t>*>(&ids));
}

}  // namespace radical::particles
