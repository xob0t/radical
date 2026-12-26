// Loads AnimationClip (74), AnimatorController (91) and AnimatorOverrideController (221) from serialized files.
//
// A non-legacy player's clip keeps only Unity's runtime form ("muscle clip"): the editor curves (m_FloatCurves, m_PPtrCurves,
// ...) are empty, and every curve lives in m_MuscleClip.m_Clip as streamed (Hermite segments), dense (sampled) and
// constant data, in that order, bound to the scene by m_ClipBindingConstant.genericBindings. The streamed data is a
// list of frames: float time, int32 key count, then per key int32 curve index and four floats (the cubic's a, b, c
// and the value d), the first frame at -FLT_MAX and the last at +inf with no keys. Discrete curves (PPtr and int
// curves) follow the continuous ones in the streamed data (discreteCurveCount, 2022.1+).
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstring>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "animation/animator_internal.h"
#include "animation/data.h"
#include "animation/humanoid.h"
#include "animation/objects.h"
#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "core/det_math.h"
#include "core/env_switch.h"
#include "core/log.h"
#include "core/object.h"
#include "core/unity_math.h"
#include "serialize/asset_db.h"
#include "serialize/serialized_file.h"
#include "core/mutex.h"

namespace radical::anim {

static const uint32_t* crc32_table() {
    static uint32_t table[256];
    static const bool built = [] {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u)));
            table[i] = c;
        }
        return true;
    }();
    (void)built;
    return table;
}

uint32_t crc32_update(uint32_t crc, const char* s, size_t n) {
    const uint32_t* table = crc32_table();
    for (size_t i = 0; i < n; i++) crc = table[(crc ^ uint8_t(s[i])) & 0xff] ^ (crc >> 8);
    return crc;
}

uint32_t crc32(const char* s, size_t n) { return crc32_update(0xffffffffu, s, n) ^ 0xffffffffu; }

uint32_t crc32_utf16(const uint16_t* s, size_t n) {
    if (!s || n == 0) return 0u;
    const uint32_t* table = crc32_table();
    uint32_t crc = 0xffffffffu;
    size_t i = 0;
    // Fast path: pure ASCII prefix hashed directly without intermediate buffer.
    for (; i < n; i++) {
        const uint16_t u = s[i];
        if (u >= 0x80u) break;
        crc = table[(crc ^ uint8_t(u)) & 0xffu] ^ (crc >> 8);
    }
    // Streaming UTF-8 encoding for any non-ASCII tail (exact parity with managed::utf16_to_utf8).
    for (; i < n; i++) {
        uint32_t c = s[i];
        if (c >= 0xd800u && c < 0xdc00u && i + 1 < n && s[i + 1] >= 0xdc00u && s[i + 1] < 0xe000u) {
            c = 0x10000u + ((c - 0xd800u) << 10) + (s[i + 1] - 0xdc00u);
            i++;
        }
        if (c < 0x80u) {
            crc = table[(crc ^ uint8_t(c)) & 0xffu] ^ (crc >> 8);
        } else if (c < 0x800u) {
            crc = table[(crc ^ uint8_t(0xc0u | (c >> 6))) & 0xffu] ^ (crc >> 8);
            crc = table[(crc ^ uint8_t(0x80u | (c & 0x3fu))) & 0xffu] ^ (crc >> 8);
        } else if (c < 0x10000u) {
            crc = table[(crc ^ uint8_t(0xe0u | (c >> 12))) & 0xffu] ^ (crc >> 8);
            crc = table[(crc ^ uint8_t(0x80u | ((c >> 6) & 0x3fu))) & 0xffu] ^ (crc >> 8);
            crc = table[(crc ^ uint8_t(0x80u | (c & 0x3fu))) & 0xffu] ^ (crc >> 8);
        } else {
            crc = table[(crc ^ uint8_t(0xf0u | (c >> 18))) & 0xffu] ^ (crc >> 8);
            crc = table[(crc ^ uint8_t(0x80u | ((c >> 12) & 0x3fu))) & 0xffu] ^ (crc >> 8);
            crc = table[(crc ^ uint8_t(0x80u | ((c >> 6) & 0x3fu))) & 0xffu] ^ (crc >> 8);
            crc = table[(crc ^ uint8_t(0x80u | (c & 0x3fu))) & 0xffu] ^ (crc >> 8);
        }
    }
    return crc ^ 0xffffffffu;
}

namespace {

namespace ser = serialize;
namespace u = serialize::unity;

// ---- element tables for vectors of scalars ----

const ser::Field kF32Elem[] = {{"", ser::FieldKind::F32, 0}};
const ser::FieldTable kF32Table = {"float", kF32Elem, 1};
const ser::ArrayOps kF32Vec = {&kF32Table, ser::vec_resize<std::vector<float>>, ser::vec_at<std::vector<float>>};

const ser::Field kU32Elem[] = {{"", ser::FieldKind::U32, 0}};
const ser::FieldTable kU32Table = {"uint", kU32Elem, 1};
const ser::ArrayOps kU32Vec = {&kU32Table, ser::vec_resize<std::vector<uint32_t>>, ser::vec_at<std::vector<uint32_t>>};

const ser::Field kI32Elem[] = {{"", ser::FieldKind::I32, 0}};
const ser::FieldTable kI32Table = {"int", kI32Elem, 1};
const ser::ArrayOps kI32Vec = {&kI32Table, ser::vec_resize<std::vector<int32_t>>, ser::vec_at<std::vector<int32_t>>};

const ser::Field kU8Elem[] = {{"", ser::FieldKind::U8, 0}};
const ser::FieldTable kU8Table = {"bool", kU8Elem, 1};
const ser::ArrayOps kU8Vec = {&kU8Table, ser::vec_resize<std::vector<uint8_t>>, ser::vec_at<std::vector<uint8_t>>};

const ser::Field kV2Elem[] = {{"x", ser::FieldKind::F32, RADICAL_SER_OFF(Vector2, x)}, {"y", ser::FieldKind::F32, RADICAL_SER_OFF(Vector2, y)}};
const ser::FieldTable kV2Table = {"Vector2f", kV2Elem, 2};
const ser::ArrayOps kV2Vec = {&kV2Table, ser::vec_resize<std::vector<Vector2>>, ser::vec_at<std::vector<Vector2>>};

const ser::Field kPPtrElem[] = {{"", ser::FieldKind::Struct, 0, &u::PPtr::kFields}};
const ser::FieldTable kPPtrTable = {"PPtr", kPPtrElem, 1};
const ser::ArrayOps kPPtrVec = {&kPPtrTable, ser::vec_resize<std::vector<u::PPtr>>, ser::vec_at<std::vector<u::PPtr>>};

// ---- AnimationClip ----

const ser::Field kEndpointFields[] = {
    {"m_Start", ser::FieldKind::F32, RADICAL_SER_OFF(CurveEndpoints, start)},
    {"m_Stop", ser::FieldKind::F32, RADICAL_SER_OFF(CurveEndpoints, stop)},
};
const ser::FieldTable kEndpointTable = {"ValueDelta", kEndpointFields, 2};
const ser::ArrayOps kEndpointVec = {&kEndpointTable, ser::vec_resize<std::vector<CurveEndpoints>>,
                                    ser::vec_at<std::vector<CurveEndpoints>>};

struct BindingData {
    uint32_t path = 0, attribute = 0;
    u::PPtr script;
    int32_t type_id = 0;
    uint8_t custom_type = 0, is_pptr = 0, is_int = 0;
};
const ser::Field kBindingFields[] = {
    {"path", ser::FieldKind::U32, RADICAL_SER_OFF(BindingData, path)},
    {"attribute", ser::FieldKind::U32, RADICAL_SER_OFF(BindingData, attribute)},
    {"script", ser::FieldKind::Struct, RADICAL_SER_OFF(BindingData, script), &u::PPtr::kFields},
    {"typeID", ser::FieldKind::I32, RADICAL_SER_OFF(BindingData, type_id)},
    {"customType", ser::FieldKind::U8, RADICAL_SER_OFF(BindingData, custom_type)},
    {"isPPtrCurve", ser::FieldKind::U8, RADICAL_SER_OFF(BindingData, is_pptr)},
    {"isIntCurve", ser::FieldKind::U8, RADICAL_SER_OFF(BindingData, is_int), nullptr, nullptr, true},
};
const ser::FieldTable kBindingTable = {"GenericBinding", kBindingFields, sizeof kBindingFields / sizeof kBindingFields[0]};
const ser::ArrayOps kBindingVec = {&kBindingTable, ser::vec_resize<std::vector<BindingData>>,
                                   ser::vec_at<std::vector<BindingData>>};

// Lightweight binding subset decoded at Tier 1 to extract Animator parameter curve hashes without
// retaining GenericBinding arrays or decoding script PPtrs / ClipData.
struct HeaderBindingData {
    uint32_t path = 0, attribute = 0;
    int32_t type_id = 0;
    uint8_t custom_type = 0, is_pptr = 0, is_int = 0;
};
const ser::Field kHeaderBindingFields[] = {
    {"path", ser::FieldKind::U32, RADICAL_SER_OFF(HeaderBindingData, path)},
    {"attribute", ser::FieldKind::U32, RADICAL_SER_OFF(HeaderBindingData, attribute)},
    {"typeID", ser::FieldKind::I32, RADICAL_SER_OFF(HeaderBindingData, type_id)},
    {"customType", ser::FieldKind::U8, RADICAL_SER_OFF(HeaderBindingData, custom_type)},
    {"isPPtrCurve", ser::FieldKind::U8, RADICAL_SER_OFF(HeaderBindingData, is_pptr)},
    {"isIntCurve", ser::FieldKind::U8, RADICAL_SER_OFF(HeaderBindingData, is_int), nullptr, nullptr, true},
};
const ser::FieldTable kHeaderBindingTable = {"GenericBinding.Header", kHeaderBindingFields,
                                             uint32_t(std::size(kHeaderBindingFields))};
const ser::ArrayOps kHeaderBindingVec = {&kHeaderBindingTable, ser::vec_resize<std::vector<HeaderBindingData>>,
                                         ser::vec_at<std::vector<HeaderBindingData>>};

struct EventData {
    float time = 0;
    std::string function, data;
    u::PPtr object;
    float float_param = 0;
    int32_t int_param = 0, message_options = 0;
};
const ser::Field kEventFields[] = {
    {"time", ser::FieldKind::F32, RADICAL_SER_OFF(EventData, time)},
    {"functionName", ser::FieldKind::String, RADICAL_SER_OFF(EventData, function)},
    {"data", ser::FieldKind::String, RADICAL_SER_OFF(EventData, data)},
    {"objectReferenceParameter", ser::FieldKind::Struct, RADICAL_SER_OFF(EventData, object), &u::PPtr::kFields},
    {"floatParameter", ser::FieldKind::F32, RADICAL_SER_OFF(EventData, float_param)},
    {"intParameter", ser::FieldKind::I32, RADICAL_SER_OFF(EventData, int_param)},
    {"messageOptions", ser::FieldKind::I32, RADICAL_SER_OFF(EventData, message_options)},
};
const ser::FieldTable kEventTable = {"AnimationEvent", kEventFields, sizeof kEventFields / sizeof kEventFields[0]};
const ser::ArrayOps kEventVec = {&kEventTable, ser::vec_resize<std::vector<EventData>>,
                                 ser::vec_at<std::vector<EventData>>};

// Legacy clips keep the authoring curves. Vector and quaternion keyframes share the
// same fields (w is absent for vectors). Convert each channel to the normal streamed
// sampler's cubic segments once at load time.
struct LegacyKey {
    float time = 0;
    float value[4]{}, in[4]{}, out[4]{};
};
struct LegacyCurve {
    std::string path, attribute;
    std::vector<LegacyKey> keys;
    int32_t class_id = 0;
    u::PPtr script;
};

const ser::Field kChannels[] = {
    {"x", ser::FieldKind::F32, 0}, {"y", ser::FieldKind::F32, 4}, {"z", ser::FieldKind::F32, 8},
    {"w", ser::FieldKind::F32, 12, nullptr, nullptr, true},
};
const ser::FieldTable kChannelTable = {"channels", kChannels, std::size(kChannels)};
const ser::Field kKeyFields[] = {
    {"time", ser::FieldKind::F32, RADICAL_SER_OFF(LegacyKey, time)},
    {"value", ser::FieldKind::Struct, RADICAL_SER_OFF(LegacyKey, value), &kChannelTable},
    {"inSlope", ser::FieldKind::Struct, RADICAL_SER_OFF(LegacyKey, in), &kChannelTable},
    {"outSlope", ser::FieldKind::Struct, RADICAL_SER_OFF(LegacyKey, out), &kChannelTable},
};
const ser::Field kScalarKeyFields[] = {
    {"time", ser::FieldKind::F32, RADICAL_SER_OFF(LegacyKey, time)},
    {"value", ser::FieldKind::F32, RADICAL_SER_OFF(LegacyKey, value)},
    {"inSlope", ser::FieldKind::F32, RADICAL_SER_OFF(LegacyKey, in)},
    {"outSlope", ser::FieldKind::F32, RADICAL_SER_OFF(LegacyKey, out)},
};
const ser::FieldTable kKeyTable = {"Keyframe", kKeyFields, std::size(kKeyFields)};
const ser::FieldTable kScalarKeyTable = {"Keyframe", kScalarKeyFields, std::size(kScalarKeyFields)};
using Keys = std::vector<LegacyKey>;
const ser::ArrayOps kKeys = {&kKeyTable, ser::vec_resize<Keys>, ser::vec_at<Keys>};
const ser::ArrayOps kScalarKeys = {&kScalarKeyTable, ser::vec_resize<Keys>, ser::vec_at<Keys>};
const ser::Field kCurveFields[] = {
    {"path", ser::FieldKind::String, RADICAL_SER_OFF(LegacyCurve, path)},
    {"curve.m_Curve", ser::FieldKind::Array, RADICAL_SER_OFF(LegacyCurve, keys), nullptr, &kKeys},
};
const ser::Field kScalarCurveFields[] = {
    {"path", ser::FieldKind::String, RADICAL_SER_OFF(LegacyCurve, path)},
    {"curve.m_Curve", ser::FieldKind::Array, RADICAL_SER_OFF(LegacyCurve, keys), nullptr, &kScalarKeys},
    {"attribute", ser::FieldKind::String, RADICAL_SER_OFF(LegacyCurve, attribute)},
    {"classID", ser::FieldKind::I32, RADICAL_SER_OFF(LegacyCurve, class_id)},
    {"script", ser::FieldKind::Struct, RADICAL_SER_OFF(LegacyCurve, script), &u::PPtr::kFields},
};
const ser::FieldTable kCurveTable = {"TransformCurve", kCurveFields, std::size(kCurveFields)};
const ser::FieldTable kScalarCurveTable = {"FloatCurve", kScalarCurveFields, std::size(kScalarCurveFields)};
using Curves = std::vector<LegacyCurve>;
const ser::ArrayOps kCurves = {&kCurveTable, ser::vec_resize<Curves>, ser::vec_at<Curves>};
const ser::ArrayOps kScalarCurves = {&kScalarCurveTable, ser::vec_resize<Curves>, ser::vec_at<Curves>};

struct ClipHeaderRaw {
    std::string name;
    bool legacy = false;
    int32_t wrap_mode = 0;
    float sample_rate = 60.0f;
    float start_time = 0.0f, stop_time = 0.0f;
    bool loop_time = false;
    std::vector<HeaderBindingData> bindings;
    ser::BlobRef pptrs_span;
    ser::BlobRef events_span;
};
const ser::Field kClipHeaderFields[] = {
    {"m_Name", ser::FieldKind::String, RADICAL_SER_OFF(ClipHeaderRaw, name)},
    {"m_Legacy", ser::FieldKind::Bool, RADICAL_SER_OFF(ClipHeaderRaw, legacy), nullptr, nullptr, true},
    {"m_WrapMode", ser::FieldKind::I32, RADICAL_SER_OFF(ClipHeaderRaw, wrap_mode), nullptr, nullptr, true},
    {"m_SampleRate", ser::FieldKind::F32, RADICAL_SER_OFF(ClipHeaderRaw, sample_rate), nullptr, nullptr, true},
    {"m_MuscleClip.m_StartTime", ser::FieldKind::F32, RADICAL_SER_OFF(ClipHeaderRaw, start_time), nullptr, nullptr, true},
    {"m_MuscleClip.m_StopTime", ser::FieldKind::F32, RADICAL_SER_OFF(ClipHeaderRaw, stop_time), nullptr, nullptr, true},
    {"m_MuscleClip.m_LoopTime", ser::FieldKind::Bool, RADICAL_SER_OFF(ClipHeaderRaw, loop_time), nullptr, nullptr, true},
    {"m_ClipBindingConstant.genericBindings", ser::FieldKind::Array, RADICAL_SER_OFF(ClipHeaderRaw, bindings), nullptr,
     &kHeaderBindingVec, true},
    {"m_ClipBindingConstant.pptrCurveMapping", ser::FieldKind::RawSpan, RADICAL_SER_OFF(ClipHeaderRaw, pptrs_span), nullptr,
     nullptr, true},
    {"m_Events", ser::FieldKind::RawSpan, RADICAL_SER_OFF(ClipHeaderRaw, events_span), nullptr, nullptr, true},
};
const ser::FieldTable kClipHeaderTable = {"AnimationClip.Header", kClipHeaderFields,
                                          uint32_t(std::size(kClipHeaderFields))};

struct ClipBindingsRaw {
    float start_time = 0.0f, stop_time = 0.0f;
    bool loop_time = false, loop_blend = false;
    bool bake_xz = true, bake_y = true, bake_rotation = true;
    uint32_t streamed_curves = 0;
    uint32_t discrete_curves = 0;
    int32_t dense_frames = 0;
    uint32_t dense_curves = 0;
    float dense_rate = 0.0f, dense_begin = 0.0f;
    ser::BlobRef constants_span;
    std::vector<BindingData> bindings;
    std::vector<u::PPtr> pptrs;
    std::vector<EventData> events;
};
struct ClipCurvesRaw {
    std::vector<CurveEndpoints> endpoints;
    std::vector<uint32_t> streamed;
    std::vector<float> dense;
    std::vector<float> constants;
};
struct ClipNonLegacyRaw {
    float start_time = 0.0f, stop_time = 0.0f;
    bool loop_time = false, loop_blend = false;
    bool bake_xz = true, bake_y = true, bake_rotation = true;
    std::vector<CurveEndpoints> endpoints;
    std::vector<uint32_t> streamed;
    uint32_t streamed_curves = 0;
    uint32_t discrete_curves = 0;
    int32_t dense_frames = 0;
    uint32_t dense_curves = 0;
    float dense_rate = 0.0f, dense_begin = 0.0f;
    std::vector<float> dense;
    std::vector<float> constants;
    std::vector<BindingData> bindings;
    std::vector<u::PPtr> pptrs;
    std::vector<EventData> events;
};
struct ClipRaw {
    Curves position, rotation, scale, euler, floats;
    int32_t wrap_mode = 0;
    std::string name;
    bool legacy = false;
    float sample_rate = 60.0f;
    float start_time = 0, stop_time = 0;
    bool loop_time = false, loop_blend = false;
    bool bake_xz = true, bake_y = true, bake_rotation = true;
    std::vector<CurveEndpoints> endpoints;
    std::vector<uint32_t> streamed;
    uint32_t streamed_curves = 0;
    uint32_t discrete_curves = 0;
    int32_t dense_frames = 0;
    uint32_t dense_curves = 0;
    float dense_rate = 0, dense_begin = 0;
    std::vector<float> dense;
    std::vector<float> constants;
    std::vector<BindingData> bindings;
    std::vector<u::PPtr> pptrs;
    std::vector<EventData> events;
};
#define CLIP "m_MuscleClip.m_Clip.data."
const ser::Field kClipBindingsFields[] = {
    {"m_MuscleClip.m_StartTime", ser::FieldKind::F32, RADICAL_SER_OFF(ClipBindingsRaw, start_time), nullptr, nullptr, true},
    {"m_MuscleClip.m_StopTime", ser::FieldKind::F32, RADICAL_SER_OFF(ClipBindingsRaw, stop_time), nullptr, nullptr, true},
    {"m_MuscleClip.m_LoopTime", ser::FieldKind::Bool, RADICAL_SER_OFF(ClipBindingsRaw, loop_time), nullptr, nullptr, true},
    {"m_MuscleClip.m_LoopBlend", ser::FieldKind::Bool, RADICAL_SER_OFF(ClipBindingsRaw, loop_blend), nullptr, nullptr, true},
    {"m_MuscleClip.m_LoopBlendPositionXZ", ser::FieldKind::Bool, RADICAL_SER_OFF(ClipBindingsRaw, bake_xz), nullptr, nullptr, true},
    {"m_MuscleClip.m_LoopBlendPositionY", ser::FieldKind::Bool, RADICAL_SER_OFF(ClipBindingsRaw, bake_y), nullptr, nullptr, true},
    {"m_MuscleClip.m_LoopBlendOrientation", ser::FieldKind::Bool, RADICAL_SER_OFF(ClipBindingsRaw, bake_rotation), nullptr, nullptr, true},
    {CLIP "m_StreamedClip.curveCount", ser::FieldKind::U32, RADICAL_SER_OFF(ClipBindingsRaw, streamed_curves), nullptr,
     nullptr, true},
    {CLIP "m_StreamedClip.discreteCurveCount", ser::FieldKind::U32, RADICAL_SER_OFF(ClipBindingsRaw, discrete_curves),
     nullptr, nullptr, true},
    {CLIP "m_DenseClip.m_FrameCount", ser::FieldKind::I32, RADICAL_SER_OFF(ClipBindingsRaw, dense_frames), nullptr, nullptr,
     true},
    {CLIP "m_DenseClip.m_CurveCount", ser::FieldKind::U32, RADICAL_SER_OFF(ClipBindingsRaw, dense_curves), nullptr, nullptr,
     true},
    {CLIP "m_DenseClip.m_SampleRate", ser::FieldKind::F32, RADICAL_SER_OFF(ClipBindingsRaw, dense_rate), nullptr, nullptr,
     true},
    {CLIP "m_DenseClip.m_BeginTime", ser::FieldKind::F32, RADICAL_SER_OFF(ClipBindingsRaw, dense_begin), nullptr, nullptr,
     true},
    {CLIP "m_ConstantClip.data", ser::FieldKind::RawSpan, RADICAL_SER_OFF(ClipBindingsRaw, constants_span), nullptr, nullptr,
     true},
    {"m_ClipBindingConstant.genericBindings", ser::FieldKind::Array, RADICAL_SER_OFF(ClipBindingsRaw, bindings), nullptr,
     &kBindingVec, true},
    {"m_ClipBindingConstant.pptrCurveMapping", ser::FieldKind::Array, RADICAL_SER_OFF(ClipBindingsRaw, pptrs), nullptr,
     &kPPtrVec, true},
    {"m_Events", ser::FieldKind::Array, RADICAL_SER_OFF(ClipBindingsRaw, events), nullptr, &kEventVec, true},
};
const ser::FieldTable kClipBindingsTable = {"AnimationClip.Bindings", kClipBindingsFields,
                                            uint32_t(std::size(kClipBindingsFields))};

const ser::Field kClipCurvesFields[] = {
    {"m_MuscleClip.m_ValueArrayDelta", ser::FieldKind::Array, RADICAL_SER_OFF(ClipCurvesRaw, endpoints), nullptr,
     &kEndpointVec, true},
    {CLIP "m_StreamedClip.data", ser::FieldKind::Array, RADICAL_SER_OFF(ClipCurvesRaw, streamed), nullptr, &kU32Vec, true},
    {CLIP "m_DenseClip.m_SampleArray", ser::FieldKind::Array, RADICAL_SER_OFF(ClipCurvesRaw, dense), nullptr, &kF32Vec, true},
    {CLIP "m_ConstantClip.data", ser::FieldKind::Array, RADICAL_SER_OFF(ClipCurvesRaw, constants), nullptr, &kF32Vec, true},
};
const ser::FieldTable kClipCurvesTable = {"AnimationClip.Curves", kClipCurvesFields,
                                          uint32_t(std::size(kClipCurvesFields))};

const ser::Field kClipCurvesNoLoopFields[] = {
    {CLIP "m_StreamedClip.data", ser::FieldKind::Array, RADICAL_SER_OFF(ClipCurvesRaw, streamed), nullptr, &kU32Vec, true},
    {CLIP "m_DenseClip.m_SampleArray", ser::FieldKind::Array, RADICAL_SER_OFF(ClipCurvesRaw, dense), nullptr, &kF32Vec, true},
    {CLIP "m_ConstantClip.data", ser::FieldKind::Array, RADICAL_SER_OFF(ClipCurvesRaw, constants), nullptr, &kF32Vec, true},
};
const ser::FieldTable kClipCurvesNoLoopTable = {"AnimationClip.CurvesNoLoop", kClipCurvesNoLoopFields,
                                                uint32_t(std::size(kClipCurvesNoLoopFields))};

const ser::Field kClipNonLegacyFields[] = {
    {"m_MuscleClip.m_StartTime", ser::FieldKind::F32, RADICAL_SER_OFF(ClipNonLegacyRaw, start_time), nullptr, nullptr, true},
    {"m_MuscleClip.m_StopTime", ser::FieldKind::F32, RADICAL_SER_OFF(ClipNonLegacyRaw, stop_time), nullptr, nullptr, true},
    {"m_MuscleClip.m_LoopTime", ser::FieldKind::Bool, RADICAL_SER_OFF(ClipNonLegacyRaw, loop_time), nullptr, nullptr, true},
    {"m_MuscleClip.m_LoopBlend", ser::FieldKind::Bool, RADICAL_SER_OFF(ClipNonLegacyRaw, loop_blend), nullptr, nullptr, true},
    {"m_MuscleClip.m_LoopBlendPositionXZ", ser::FieldKind::Bool, RADICAL_SER_OFF(ClipNonLegacyRaw, bake_xz), nullptr, nullptr, true},
    {"m_MuscleClip.m_LoopBlendPositionY", ser::FieldKind::Bool, RADICAL_SER_OFF(ClipNonLegacyRaw, bake_y), nullptr, nullptr, true},
    {"m_MuscleClip.m_LoopBlendOrientation", ser::FieldKind::Bool, RADICAL_SER_OFF(ClipNonLegacyRaw, bake_rotation), nullptr, nullptr, true},
    {"m_MuscleClip.m_ValueArrayDelta", ser::FieldKind::Array, RADICAL_SER_OFF(ClipNonLegacyRaw, endpoints), nullptr,
     &kEndpointVec, true},
    {CLIP "m_StreamedClip.data", ser::FieldKind::Array, RADICAL_SER_OFF(ClipNonLegacyRaw, streamed), nullptr, &kU32Vec, true},
    {CLIP "m_StreamedClip.curveCount", ser::FieldKind::U32, RADICAL_SER_OFF(ClipNonLegacyRaw, streamed_curves), nullptr,
     nullptr, true},
    {CLIP "m_StreamedClip.discreteCurveCount", ser::FieldKind::U32, RADICAL_SER_OFF(ClipNonLegacyRaw, discrete_curves),
     nullptr, nullptr, true},
    {CLIP "m_DenseClip.m_FrameCount", ser::FieldKind::I32, RADICAL_SER_OFF(ClipNonLegacyRaw, dense_frames), nullptr, nullptr,
     true},
    {CLIP "m_DenseClip.m_CurveCount", ser::FieldKind::U32, RADICAL_SER_OFF(ClipNonLegacyRaw, dense_curves), nullptr, nullptr,
     true},
    {CLIP "m_DenseClip.m_SampleRate", ser::FieldKind::F32, RADICAL_SER_OFF(ClipNonLegacyRaw, dense_rate), nullptr, nullptr,
     true},
    {CLIP "m_DenseClip.m_BeginTime", ser::FieldKind::F32, RADICAL_SER_OFF(ClipNonLegacyRaw, dense_begin), nullptr, nullptr,
     true},
    {CLIP "m_DenseClip.m_SampleArray", ser::FieldKind::Array, RADICAL_SER_OFF(ClipNonLegacyRaw, dense), nullptr, &kF32Vec,
     true},
    {CLIP "m_ConstantClip.data", ser::FieldKind::Array, RADICAL_SER_OFF(ClipNonLegacyRaw, constants), nullptr, &kF32Vec, true},
    {"m_ClipBindingConstant.genericBindings", ser::FieldKind::Array, RADICAL_SER_OFF(ClipNonLegacyRaw, bindings), nullptr,
     &kBindingVec, true},
    {"m_ClipBindingConstant.pptrCurveMapping", ser::FieldKind::Array, RADICAL_SER_OFF(ClipNonLegacyRaw, pptrs), nullptr,
     &kPPtrVec, true},
    {"m_Events", ser::FieldKind::Array, RADICAL_SER_OFF(ClipNonLegacyRaw, events), nullptr, &kEventVec, true},
};
const ser::FieldTable kClipNonLegacyTable = {"AnimationClip.NonLegacy", kClipNonLegacyFields,
                                             uint32_t(std::size(kClipNonLegacyFields))};

const ser::Field kClipFields[] = {
    {"m_Name", ser::FieldKind::String, RADICAL_SER_OFF(ClipRaw, name)},
    {"m_Legacy", ser::FieldKind::Bool, RADICAL_SER_OFF(ClipRaw, legacy), nullptr, nullptr, true},
    {"m_WrapMode", ser::FieldKind::I32, RADICAL_SER_OFF(ClipRaw, wrap_mode), nullptr, nullptr, true},
    {"m_PositionCurves", ser::FieldKind::Array, RADICAL_SER_OFF(ClipRaw, position), nullptr, &kCurves, true},
    {"m_RotationCurves", ser::FieldKind::Array, RADICAL_SER_OFF(ClipRaw, rotation), nullptr, &kCurves, true},
    {"m_ScaleCurves", ser::FieldKind::Array, RADICAL_SER_OFF(ClipRaw, scale), nullptr, &kCurves, true},
    {"m_EulerCurves", ser::FieldKind::Array, RADICAL_SER_OFF(ClipRaw, euler), nullptr, &kCurves, true},
    {"m_FloatCurves", ser::FieldKind::Array, RADICAL_SER_OFF(ClipRaw, floats), nullptr, &kScalarCurves, true},
    {"m_SampleRate", ser::FieldKind::F32, RADICAL_SER_OFF(ClipRaw, sample_rate), nullptr, nullptr, true},
    {"m_MuscleClip.m_StartTime", ser::FieldKind::F32, RADICAL_SER_OFF(ClipRaw, start_time), nullptr, nullptr, true},
    {"m_MuscleClip.m_StopTime", ser::FieldKind::F32, RADICAL_SER_OFF(ClipRaw, stop_time), nullptr, nullptr, true},
    {"m_MuscleClip.m_LoopTime", ser::FieldKind::Bool, RADICAL_SER_OFF(ClipRaw, loop_time), nullptr, nullptr, true},
    {"m_MuscleClip.m_LoopBlend", ser::FieldKind::Bool, RADICAL_SER_OFF(ClipRaw, loop_blend), nullptr, nullptr, true},
    {"m_MuscleClip.m_LoopBlendPositionXZ", ser::FieldKind::Bool, RADICAL_SER_OFF(ClipRaw, bake_xz), nullptr, nullptr, true},
    {"m_MuscleClip.m_LoopBlendPositionY", ser::FieldKind::Bool, RADICAL_SER_OFF(ClipRaw, bake_y), nullptr, nullptr, true},
    {"m_MuscleClip.m_LoopBlendOrientation", ser::FieldKind::Bool, RADICAL_SER_OFF(ClipRaw, bake_rotation), nullptr, nullptr, true},
    {"m_MuscleClip.m_ValueArrayDelta", ser::FieldKind::Array, RADICAL_SER_OFF(ClipRaw, endpoints), nullptr, &kEndpointVec,
     true},
    {CLIP "m_StreamedClip.data", ser::FieldKind::Array, RADICAL_SER_OFF(ClipRaw, streamed), nullptr, &kU32Vec, true},
    {CLIP "m_StreamedClip.curveCount", ser::FieldKind::U32, RADICAL_SER_OFF(ClipRaw, streamed_curves), nullptr, nullptr, true},
    {CLIP "m_StreamedClip.discreteCurveCount", ser::FieldKind::U32, RADICAL_SER_OFF(ClipRaw, discrete_curves), nullptr, nullptr,
     true},
    {CLIP "m_DenseClip.m_FrameCount", ser::FieldKind::I32, RADICAL_SER_OFF(ClipRaw, dense_frames), nullptr, nullptr, true},
    {CLIP "m_DenseClip.m_CurveCount", ser::FieldKind::U32, RADICAL_SER_OFF(ClipRaw, dense_curves), nullptr, nullptr, true},
    {CLIP "m_DenseClip.m_SampleRate", ser::FieldKind::F32, RADICAL_SER_OFF(ClipRaw, dense_rate), nullptr, nullptr, true},
    {CLIP "m_DenseClip.m_BeginTime", ser::FieldKind::F32, RADICAL_SER_OFF(ClipRaw, dense_begin), nullptr, nullptr, true},
    {CLIP "m_DenseClip.m_SampleArray", ser::FieldKind::Array, RADICAL_SER_OFF(ClipRaw, dense), nullptr, &kF32Vec, true},
    {CLIP "m_ConstantClip.data", ser::FieldKind::Array, RADICAL_SER_OFF(ClipRaw, constants), nullptr, &kF32Vec, true},
    {"m_ClipBindingConstant.genericBindings", ser::FieldKind::Array, RADICAL_SER_OFF(ClipRaw, bindings), nullptr, &kBindingVec,
     true},
    {"m_ClipBindingConstant.pptrCurveMapping", ser::FieldKind::Array, RADICAL_SER_OFF(ClipRaw, pptrs), nullptr, &kPPtrVec, true},
    {"m_Events", ser::FieldKind::Array, RADICAL_SER_OFF(ClipRaw, events), nullptr, &kEventVec, true},
};
#undef CLIP
const ser::FieldTable kClipTable = {"AnimationClip", kClipFields, sizeof kClipFields / sizeof kClipFields[0]};

// Ensures a SerializedFile's object table is loaded for a deferred AnimationClip lookup
// (e.g. a clip embedded in a level* scene file whose table was released after load_scene()).
struct ScopedObjectTable {
    ser::AssetDatabase& db;
    ser::SerializedFile* file = nullptr;
    bool release_on_exit = false;

    ScopedObjectTable(ser::AssetDatabase& d, ser::SerializedFile* f) : db(d), file(f) {
        if (file && file->object_table_released() && file->ensure_object_table()) release_on_exit = true;
    }
    ~ScopedObjectTable() {
        if (release_on_exit) db.release_object_table(file);
    }
};

platform::Mutex g_clip_load_mutex;

uint8_t curves_of(const BindingData& b) {
    if (b.type_id == 4 && b.custom_type != kCustomRectTransform) {
        if (b.attribute == kTransformPosition || b.attribute == kTransformScale || b.attribute == kTransformEuler)
            return 3;
        if (b.attribute == kTransformRotation) return 4;
    }
    return 1;
}

float as_float(uint32_t bits) {
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
}

// Streamed frames -> per-curve segment lists. False (and a log line) on data that doesn't parse.
bool decode_streamed(const std::vector<uint32_t>& w, uint32_t curves, ClipData& d, const char* name) {
    std::vector<std::vector<Segment>> per(curves);
    size_t p = 0;
    while (p + 2 <= w.size()) {
        const float time = as_float(w[p]);
        const int32_t keys = int32_t(w[p + 1]);
        p += 2;
        if (keys < 0 || p + size_t(keys) * 5 > w.size()) {
            RWARN("anim", "clip %s: streamed data cut short at word %zu", name, p);
            return false;
        }
        for (int32_t k = 0; k < keys; k++, p += 5) {
            const uint32_t idx = w[p];
            if (idx >= curves) continue;
            per[idx].push_back({time, as_float(w[p + 1]), as_float(w[p + 2]), as_float(w[p + 3]), as_float(w[p + 4])});
        }
    }
    d.seg_begin.resize(curves + 1);
    size_t total = 0;
    for (auto& v : per) total += v.size();
    d.segs.clear();
    d.segs.reserve(total);
    for (uint32_t c = 0; c < curves; c++) {
        d.seg_begin[c] = uint32_t(d.segs.size());
        d.segs.insert(d.segs.end(), per[c].begin(), per[c].end());
    }
    d.seg_begin[curves] = uint32_t(d.segs.size());
    d.streamed_count = curves;
    d.normalize_streamed_sentinels();
    return true;
}

void prenormalize_const_quats(ClipData& d) {
    if (d.constants.empty()) return;
    // Pre-normalize constant rotation quaternions once at load time with the exact
    // same 1/sqrt formula used by normalize_quat_inline so runtime sampling can skip
    // per-frame sqrt+div bit-identically.
    const uint32_t const_base = d.streamed_count + d.dense_count;
    const uint32_t total = const_base + uint32_t(d.constants.size());
    float* cdata = d.constants.data();
    for (const Binding& b : d.bindings) {
        if (!b.is_pptr && b.type_id == 4 && b.attribute == kTransformRotation && b.curves == 4 &&
            b.first_curve >= const_base && b.first_curve + 4u <= total) {
            const uint32_t ci = b.first_curve - const_base;
            const float x = cdata[ci], y = cdata[ci + 1], z = cdata[ci + 2], w = cdata[ci + 3];
            const float n = std::sqrt(x * x + y * y + z * z + w * w);
            if (n > 1e-8f) {
                cdata[ci] = x / n;
                cdata[ci + 1] = y / n;
                cdata[ci + 2] = z / n;
                cdata[ci + 3] = w / n;
            }
        }
    }
}

bool populate_clip_bindings_and_events(ClipData& d, ser::SerializedFile* file, const std::vector<BindingData>& raw_bindings,
                                       const std::vector<u::PPtr>& raw_pptrs, std::vector<EventData>& raw_events,
                                       uint32_t expected_const_count, const char* name) {
    uint32_t next = 0;
    d.bindings.reserve(raw_bindings.size());
    const bool explicit_motion = std::any_of(raw_bindings.begin(), raw_bindings.end(), [](const BindingData& b) {
        return b.type_id == int32_t(ClassID::Animator) && b.custom_type == kCustomAnimatorMuscle && b.attribute < 7;
    });
    for (const BindingData& b : raw_bindings) {
        Binding x;
        x.path = b.path;
        x.attribute = b.attribute;
        x.type_id = b.type_id;
        x.custom_type = b.custom_type;
        // A clip without explicit MotionT/Q extracts unbaked components of RootT/Q as motion.
        if (!explicit_motion && b.type_id == int32_t(ClassID::Animator) && b.custom_type == kCustomAnimatorMuscle &&
            b.attribute >= 7 && b.attribute < 14 &&
            !(b.attribute >= 10 ? d.bake_rotation : b.attribute == 8 ? d.bake_y : d.bake_xz)) {
            d.extracted_root_curves = true;
            x.attribute -= 7;
        }
        x.is_pptr = b.is_pptr != 0;
        x.is_int = b.is_int != 0;
        x.curves = curves_of(b);
        x.first_curve = next;
        x.script_file_id = b.script.file_id;
        x.script_path_id = b.script.path_id;
        next += x.curves;
        if (x.type_id == 4 && x.path == 0 && x.attribute == kTransformPosition && x.custom_type != kCustomRectTransform) {
            d.has_root_curve = true;
            d.root_binding = int32_t(d.bindings.size());
        }
        d.bindings.push_back(x);
    }
    const uint32_t total_curves = d.streamed_count + d.dense_count + expected_const_count;
    bool ok = true;
    if (next != total_curves) {
        RWARN("anim", "clip %s: bindings take %u curves, the clip has %u (streamed %u, dense %u, constant %u); not played",
              name, next, total_curves, d.streamed_count, d.dense_count, expected_const_count);
        ok = false;
    }
    d.file = file;
    d.pptrs.reserve(raw_pptrs.size());
    for (const u::PPtr& p : raw_pptrs) d.pptrs.push_back({p.file_id, p.path_id});
    d.pptr_ids.assign(d.pptrs.size(), 0);
    d.pptr_resolved.assign(d.pptrs.size(), 0);
    d.binding_scripts.assign(d.bindings.size(), nullptr);
    d.binding_script_resolved.assign(d.bindings.size(), 0);
    d.events.reserve(raw_events.size());
    for (EventData& e : raw_events) {
        Event ev;
        ev.time = e.time;
        ev.function = std::move(e.function);
        ev.string_param = std::move(e.data);
        ev.object_file_id = e.object.file_id;
        ev.object_path_id = e.object.path_id;
        ev.float_param = e.float_param;
        ev.int_param = e.int_param;
        ev.message_options = e.message_options;
        d.events.push_back(std::move(ev));
    }
    std::stable_sort(d.events.begin(), d.events.end(), [](const Event& a, const Event& b) { return a.time < b.time; });
    if (!ok) {
        d.bindings.clear();
        d.has_root_curve = false;
        d.root_binding = -1;
    }
    return ok;
}

void populate_clip_curves(ClipData& d, std::vector<uint32_t>& raw_streamed, std::vector<float>& raw_dense,
                          std::vector<float>& raw_constants, const std::vector<CurveEndpoints>& raw_endpoints,
                          const char* name, bool can_clear_bindings) {
    bool ok = decode_streamed(raw_streamed, d.streamed_count, d, name);
    if (!ok) {
        d.segs.clear();
        d.seg_begin.assign(size_t(d.streamed_count) + 1, 0);
    }
    d.dense = std::move(raw_dense);
    if (d.dense_frames < 0 || d.dense.size() < size_t(d.dense_frames) * d.dense_count) {
        RWARN("anim", "clip %s: dense data has %zu samples for %d frames of %u curves", name,
              d.dense.size(), d.dense_frames, d.dense_count);
        d.dense_frames = d.dense_count ? int32_t(d.dense.size() / d.dense_count) : 0;
    }
    d.constants = std::move(raw_constants);
    // Keep constants sized to cover all bound constant indices even if a corrupt clip failed streamed decode.
    if (!d.bindings.empty()) {
        const uint32_t total_bound = d.bindings.back().first_curve + d.bindings.back().curves;
        const uint32_t const_base = d.streamed_count + d.dense_count;
        if (total_bound > const_base && d.constants.size() < size_t(total_bound - const_base)) {
            if (can_clear_bindings) ok = false;
            else d.constants.resize(size_t(total_bound - const_base), 0.0f);
        }
    }
    if (ok && d.loop_blend) d.prepare_loop_pose(raw_endpoints);
    if (!ok && can_clear_bindings) {
        d.bindings.clear();
        d.has_root_curve = false;
        d.root_binding = -1;
    } else if (ok) {
        prenormalize_const_quats(d);
    }
    d.ensure_meta();
}

void convert_legacy(ClipRaw& r, ClipData& d) {
    // The unused muscle header can carry a nominal one-second range.
    d.start = d.stop = 0;
    r.bindings.clear();
    auto append = [&](const Curves& curves, uint32_t transform_attr) {
        for (const auto& curve : curves) {
            const Keys& keys = curve.keys;
            if (keys.empty()) continue;
            d.stop = std::max(d.stop, keys.back().time);
            BindingData b;
            b.path = crc32(curve.path);
            b.type_id = transform_attr ? 4 : curve.class_id;
            // Legacy Animation samples Euler curves as ZXY (4) even with m_RotationOrder = 0.
            b.custom_type = transform_attr ? kCustomTransform : kCustomNone;
            b.attribute = transform_attr ? transform_attr : crc32(curve.attribute);
            b.script = curve.script;
            r.bindings.push_back(b);
            for (unsigned k = 0; k < curves_of(b); ++k) {
                d.segs.push_back({-FLT_MAX, 0, 0, 0, keys.front().value[k]});
                for (size_t i = 0; i < keys.size(); ++i) {
                    const LegacyKey& key = keys[i];
                    Segment s{key.time, 0, 0, 0, key.value[k]};
                    if (i + 1 < keys.size()) {
                        const LegacyKey& next = keys[i + 1];
                        const float dt = next.time - key.time;
                        // Infinite tangents are steps.
                        if (dt > 0 && std::isfinite(key.out[k]) && std::isfinite(next.in[k])) {
                            const float slope = (next.value[k] - s.d) / dt;
                            s.c = key.out[k];
                            s.b = (3 * slope - 2 * s.c - next.in[k]) / dt;
                            s.a = (s.c + next.in[k] - 2 * slope) / (dt * dt);
                        }
                    }
                    d.segs.push_back(s);
                }
                d.seg_begin.push_back(uint32_t(d.segs.size()));
            }
        }
    };
    append(r.position, kTransformPosition);
    append(r.rotation, kTransformRotation);
    append(r.euler, kTransformEuler);
    append(r.scale, kTransformScale);
    append(r.floats, 0);
    d.streamed_count = d.continuous_streamed_count = uint32_t(d.seg_begin.size() - 1);
    d.normalize_streamed_sentinels();
}

Object* load_animation_clip(ser::ObjectHandle h) {
    ClipHeaderRaw hdr;
    if (!assets::db().load_into(h, kClipHeaderTable, &hdr)) return nullptr;
    if (!hdr.legacy) {
        // Tier 1 header-only load: bindings/events (Tier 2a) and curve arrays (Tier 2b) load on demand.
        auto* c = new AnimationClip();
        c->name = std::move(hdr.name);
        c->legacy = false;
        c->wrap_mode = hdr.wrap_mode;
        c->sample_rate = hdr.sample_rate > 0.0f ? hdr.sample_rate : 60.0f;
        c->start_time = hdr.start_time;
        c->stop_time = hdr.stop_time;
        c->length = std::max(0.0f, hdr.stop_time - hdr.start_time);
        c->loop_time = hdr.loop_time;
        c->has_pptr_curves = hdr.pptrs_span.size > 4;
        c->has_events = hdr.events_span.size > 4;
        for (const HeaderBindingData& b : hdr.bindings) {
            if (b.type_id == int32_t(ClassID::Animator) && b.path == 0 && b.custom_type == 0 && !b.is_pptr && !b.is_int)
                c->param_curve_hashes.push_back(b.attribute);
        }
        if (c->param_curve_hashes.size() > 1) {
            std::sort(c->param_curve_hashes.begin(), c->param_curve_hashes.end());
            c->param_curve_hashes.erase(std::unique(c->param_curve_hashes.begin(), c->param_curve_hashes.end()),
                                        c->param_curve_hashes.end());
        }
        c->param_curve_hashes_loaded = true;
        c->source = ser::ObjectRef::from(h);
        // Ports with room for the decoded clips can pay for them while the asset
        // is hot in the loader cache, before the first bind or state transition.
        if (env_switch("RADICAL_ANIM_PRELOAD_CURVES", false)) c->ensure_curves();
        return c;
    }

    ClipRaw r;
    if (!assets::db().load_into(h, kClipTable, &r)) return nullptr;
    auto* c = new AnimationClip();
    c->name = std::move(r.name);
    c->legacy = r.legacy;
    c->wrap_mode = r.wrap_mode;
    c->sample_rate = r.sample_rate > 0.0f ? r.sample_rate : 60.0f;
    c->length = std::max(0.0f, r.stop_time - r.start_time);
    c->loop_time = r.loop_time;

    auto d = std::make_shared<ClipData>();
    d->start = r.start_time;
    d->stop = r.stop_time;
    d->loop_time = r.loop_time;
    d->loop_blend = r.loop_blend;
    d->bake_xz = r.bake_xz;
    d->bake_y = r.bake_y;
    d->bake_rotation = r.bake_rotation;
    d->streamed_count = r.streamed_curves + r.discrete_curves;
    d->continuous_streamed_count = r.streamed_curves;
    bool ok = decode_streamed(r.streamed, d->streamed_count, *d, c->name.c_str());
    d->dense_count = r.dense_curves;
    d->dense_frames = r.dense_frames;
    d->dense_rate = r.dense_rate;
    d->dense_begin = r.dense_begin;
    d->dense = std::move(r.dense);
    if (d->dense_frames < 0 || d->dense.size() < size_t(d->dense_frames) * d->dense_count) {
        RWARN("anim", "clip %s: dense data has %zu samples for %d frames of %u curves", c->name.c_str(),
              d->dense.size(), d->dense_frames, d->dense_count);
        d->dense_frames = d->dense_count ? int32_t(d->dense.size() / d->dense_count) : 0;
    }
    d->constants = std::move(r.constants);

    if (r.legacy && d->curve_count() == 0) {
        convert_legacy(r, *d);
        c->length = d->stop;
        c->loop_time = d->loop_time = r.wrap_mode == 2;
    }

    if (!populate_clip_bindings_and_events(*d, h.file, r.bindings, r.pptrs, r.events,
                                           uint32_t(d->constants.size()), c->name.c_str())) {
        ok = false;
    }
    if (ok && !r.legacy && r.loop_blend) d->prepare_loop_pose(r.endpoints);
    if (!ok) {
        d->bindings.clear();
        d->has_root_curve = false;
        d->root_binding = -1;
    } else {
        prenormalize_const_quats(*d);
    }
    c->start_time = d->start;
    c->stop_time = d->stop;
    c->has_pptr_curves = !d->pptrs.empty();
    c->has_events = !d->events.empty();
    d->curves_loaded.store(true, std::memory_order_relaxed);
    d->ensure_meta();
    c->data = std::move(d);
    c->sync_param_curve_hashes_from_data();
    return c;
}

std::shared_ptr<ClipData> decode_clip_bindings_from_source(const ser::ObjectRef& source, const char* name,
                                                           bool& out_curves_ready) {
    out_curves_ready = true;
    if (!source || !assets::is_open()) return nullptr;
    ser::AssetDatabase& db = assets::db();
    ScopedObjectTable table_scope(db, source.file);
    const ser::ObjectHandle h = db.find(source.file, source.path_id);
    if (!h) return nullptr;
    ClipBindingsRaw r;
    if (!db.load_into(h, kClipBindingsTable, &r)) return nullptr;

    auto d = std::make_shared<ClipData>();
    d->start = r.start_time;
    d->stop = r.stop_time;
    d->loop_time = r.loop_time;
    d->loop_blend = r.loop_blend;
    d->bake_xz = r.bake_xz;
    d->bake_y = r.bake_y;
    d->bake_rotation = r.bake_rotation;
    d->streamed_count = r.streamed_curves + r.discrete_curves;
    d->continuous_streamed_count = r.streamed_curves;
    d->dense_count = r.dense_curves;
    d->dense_frames = r.dense_frames;
    d->dense_rate = r.dense_rate;
    d->dense_begin = r.dense_begin;
    const uint32_t expected_const_count = r.constants_span.size >= 4 ? (r.constants_span.size - 4) / 4 : 0;
    populate_clip_bindings_and_events(*d, h.file, r.bindings, r.pptrs, r.events, expected_const_count, name);
    const bool ready = d->bindings.empty();
    d->curves_loaded.store(ready, std::memory_order_relaxed);
    out_curves_ready = ready;
    return d;
}

std::shared_ptr<ClipData> decode_clip_full_from_source(const ser::ObjectRef& source, const char* name) {
    if (!source || !assets::is_open()) return nullptr;
    ser::AssetDatabase& db = assets::db();
    ScopedObjectTable table_scope(db, source.file);
    const ser::ObjectHandle h = db.find(source.file, source.path_id);
    if (!h) return nullptr;
    ClipNonLegacyRaw r;
    if (!db.load_into(h, kClipNonLegacyTable, &r)) return nullptr;

    auto d = std::make_shared<ClipData>();
    d->start = r.start_time;
    d->stop = r.stop_time;
    d->loop_time = r.loop_time;
    d->loop_blend = r.loop_blend;
    d->bake_xz = r.bake_xz;
    d->bake_y = r.bake_y;
    d->bake_rotation = r.bake_rotation;
    d->streamed_count = r.streamed_curves + r.discrete_curves;
    d->continuous_streamed_count = r.streamed_curves;
    d->dense_count = r.dense_curves;
    d->dense_frames = r.dense_frames;
    d->dense_rate = r.dense_rate;
    d->dense_begin = r.dense_begin;
    const bool bindings_ok = populate_clip_bindings_and_events(
        *d, h.file, r.bindings, r.pptrs, r.events, uint32_t(r.constants.size()), name);
    if (bindings_ok && !d->bindings.empty()) {
        populate_clip_curves(*d, r.streamed, r.dense, r.constants, r.endpoints, name, /*can_clear_bindings=*/true);
    } else {
        d->ensure_meta();
    }
    d->curves_loaded.store(true, std::memory_order_relaxed);
    return d;
}

void decode_clip_curves_into(ClipData& d, const ser::ObjectRef& source, const char* name) {
    auto zero_fill_curves = [&]() {
        d.segs.clear();
        d.seg_begin.assign(size_t(d.streamed_count) + 1, 0);
        d.dense.clear();
        d.dense_frames = 0;
        d.constants.clear();
        if (!d.bindings.empty()) {
            const uint32_t total_bound = d.bindings.back().first_curve + d.bindings.back().curves;
            const uint32_t const_base = d.streamed_count + d.dense_count;
            if (total_bound > const_base) d.constants.assign(size_t(total_bound - const_base), 0.0f);
        }
        d.ensure_meta();
        d.curves_loaded.store(true, std::memory_order_release);
    };
    if (!source || !assets::is_open()) {
        zero_fill_curves();
        return;
    }
    ser::AssetDatabase& db = assets::db();
    ScopedObjectTable table_scope(db, source.file);
    const ser::ObjectHandle h = db.find(source.file, source.path_id);
    if (!h) {
        zero_fill_curves();
        return;
    }
    ClipCurvesRaw r;
    const ser::FieldTable& table = d.loop_blend ? kClipCurvesTable : kClipCurvesNoLoopTable;
    if (!db.load_into(h, table, &r)) {
        zero_fill_curves();
        return;
    }
    populate_clip_curves(d, r.streamed, r.dense, r.constants, r.endpoints, name, /*can_clear_bindings=*/false);
    d.curves_loaded.store(true, std::memory_order_release);
}

// ---- AnimatorController ----

struct ConditionData {
    uint32_t mode = 0, event = 0;
    float threshold = 0, exit_time = 0;
};
const ser::Field kConditionFields[] = {
    {"data.m_ConditionMode", ser::FieldKind::U32, RADICAL_SER_OFF(ConditionData, mode)},
    {"data.m_EventID", ser::FieldKind::U32, RADICAL_SER_OFF(ConditionData, event)},
    {"data.m_EventThreshold", ser::FieldKind::F32, RADICAL_SER_OFF(ConditionData, threshold)},
    {"data.m_ExitTime", ser::FieldKind::F32, RADICAL_SER_OFF(ConditionData, exit_time), nullptr, nullptr, true},
};
const ser::FieldTable kConditionTable = {"ConditionConstant", kConditionFields, 4};
const ser::ArrayOps kConditionVec = {&kConditionTable, ser::vec_resize<std::vector<ConditionData>>,
                                     ser::vec_at<std::vector<ConditionData>>};

struct TransitionData {
    std::vector<ConditionData> conditions;
    uint32_t destination = 0, full_path = 0, id = 0, user_id = 0;
    float duration = 0, offset = 0, exit_time = 0;
    bool has_exit_time = false, fixed_duration = false;
    int32_t interruption = 0;
    bool ordered = true, to_self = true;
};
const ser::Field kTransitionFields[] = {
    {"data.m_ConditionConstantArray", ser::FieldKind::Array, RADICAL_SER_OFF(TransitionData, conditions), nullptr, &kConditionVec,
     true},
    {"data.m_DestinationState", ser::FieldKind::U32, RADICAL_SER_OFF(TransitionData, destination)},
    {"data.m_FullPathID", ser::FieldKind::U32, RADICAL_SER_OFF(TransitionData, full_path), nullptr, nullptr, true},
    {"data.m_ID", ser::FieldKind::U32, RADICAL_SER_OFF(TransitionData, id), nullptr, nullptr, true},
    {"data.m_UserID", ser::FieldKind::U32, RADICAL_SER_OFF(TransitionData, user_id), nullptr, nullptr, true},
    {"data.m_TransitionDuration", ser::FieldKind::F32, RADICAL_SER_OFF(TransitionData, duration)},
    {"data.m_TransitionOffset", ser::FieldKind::F32, RADICAL_SER_OFF(TransitionData, offset)},
    {"data.m_ExitTime", ser::FieldKind::F32, RADICAL_SER_OFF(TransitionData, exit_time), nullptr, nullptr, true},
    {"data.m_HasExitTime", ser::FieldKind::Bool, RADICAL_SER_OFF(TransitionData, has_exit_time), nullptr, nullptr, true},
    {"data.m_HasFixedDuration", ser::FieldKind::Bool, RADICAL_SER_OFF(TransitionData, fixed_duration), nullptr, nullptr, true},
    {"data.m_InterruptionSource", ser::FieldKind::I32, RADICAL_SER_OFF(TransitionData, interruption), nullptr, nullptr, true},
    {"data.m_OrderedInterruption", ser::FieldKind::Bool, RADICAL_SER_OFF(TransitionData, ordered), nullptr, nullptr, true},
    {"data.m_CanTransitionToSelf", ser::FieldKind::Bool, RADICAL_SER_OFF(TransitionData, to_self), nullptr, nullptr, true},
};
const ser::FieldTable kTransitionTable = {"TransitionConstant", kTransitionFields,
                                          sizeof kTransitionFields / sizeof kTransitionFields[0]};
const ser::ArrayOps kTransitionVec = {&kTransitionTable, ser::vec_resize<std::vector<TransitionData>>,
                                      ser::vec_at<std::vector<TransitionData>>};

using NeighborList = std::vector<uint32_t>;
const ser::Field kNeighborFields[] = {{"m_NeighborArray", ser::FieldKind::Array, 0, nullptr, &kU32Vec}};
const ser::FieldTable kNeighborTable = {"MotionNeighborList", kNeighborFields, 1};
const ser::ArrayOps kNeighborVec = {&kNeighborTable, ser::vec_resize<std::vector<NeighborList>>,
                                    ser::vec_at<std::vector<NeighborList>>};

struct BlendNodeData {
    uint32_t type = 0, event_x = 0xffffffffu, event_y = 0xffffffffu;
    std::vector<uint32_t> children;
    std::vector<float> thresholds;
    std::vector<Vector2> positions;
    std::vector<float> magnitudes, pair_inverses;
    std::vector<Vector2> pair_vectors;
    std::vector<NeighborList> neighbors;
    std::vector<uint32_t> direct;
    uint32_t clip_id = 0xffffffffu;
    float duration = 0, cycle_offset = 0;
};
const ser::Field kBlendNodeFields[] = {
    {"data.m_BlendType", ser::FieldKind::U32, RADICAL_SER_OFF(BlendNodeData, type), nullptr, nullptr, true},
    {"data.m_BlendEventID", ser::FieldKind::U32, RADICAL_SER_OFF(BlendNodeData, event_x), nullptr, nullptr, true},
    {"data.m_BlendEventYID", ser::FieldKind::U32, RADICAL_SER_OFF(BlendNodeData, event_y), nullptr, nullptr, true},
    {"data.m_ChildIndices", ser::FieldKind::Array, RADICAL_SER_OFF(BlendNodeData, children), nullptr, &kU32Vec, true},
    {"data.m_Blend1dData.data.m_ChildThresholdArray", ser::FieldKind::Array, RADICAL_SER_OFF(BlendNodeData, thresholds), nullptr,
     &kF32Vec, true},
    {"data.m_Blend2dData.data.m_ChildPositionArray", ser::FieldKind::Array, RADICAL_SER_OFF(BlendNodeData, positions), nullptr,
     &kV2Vec, true},
    {"data.m_Blend2dData.data.m_ChildMagnitudeArray", ser::FieldKind::Array, RADICAL_SER_OFF(BlendNodeData, magnitudes),
     nullptr, &kF32Vec, true},
    {"data.m_Blend2dData.data.m_ChildPairVectorArray", ser::FieldKind::Array, RADICAL_SER_OFF(BlendNodeData, pair_vectors),
     nullptr, &kV2Vec, true},
    {"data.m_Blend2dData.data.m_ChildPairAvgMagInvArray", ser::FieldKind::Array, RADICAL_SER_OFF(BlendNodeData, pair_inverses),
     nullptr, &kF32Vec, true},
    {"data.m_Blend2dData.data.m_ChildNeighborListArray", ser::FieldKind::Array, RADICAL_SER_OFF(BlendNodeData, neighbors),
     nullptr, &kNeighborVec, true},
    {"data.m_BlendDirectData.data.m_ChildBlendEventIDArray", ser::FieldKind::Array, RADICAL_SER_OFF(BlendNodeData, direct),
     nullptr, &kU32Vec, true},
    {"data.m_ClipID", ser::FieldKind::U32, RADICAL_SER_OFF(BlendNodeData, clip_id), nullptr, nullptr, true},
    {"data.m_Duration", ser::FieldKind::F32, RADICAL_SER_OFF(BlendNodeData, duration), nullptr, nullptr, true},
    {"data.m_CycleOffset", ser::FieldKind::F32, RADICAL_SER_OFF(BlendNodeData, cycle_offset), nullptr, nullptr, true},
};
const ser::FieldTable kBlendNodeTable = {"BlendTreeNodeConstant", kBlendNodeFields,
                                         sizeof kBlendNodeFields / sizeof kBlendNodeFields[0]};
const ser::ArrayOps kBlendNodeVec = {&kBlendNodeTable, ser::vec_resize<std::vector<BlendNodeData>>,
                                     ser::vec_at<std::vector<BlendNodeData>>};

struct BlendTreeData {
    std::vector<BlendNodeData> nodes;
};
const ser::Field kBlendTreeFields[] = {
    {"data.m_NodeArray", ser::FieldKind::Array, RADICAL_SER_OFF(BlendTreeData, nodes), nullptr, &kBlendNodeVec, true},
};
const ser::FieldTable kBlendTreeTable = {"BlendTreeConstant", kBlendTreeFields, 1};
const ser::ArrayOps kBlendTreeVec = {&kBlendTreeTable, ser::vec_resize<std::vector<BlendTreeData>>,
                                     ser::vec_at<std::vector<BlendTreeData>>};

struct StateData {
    std::vector<TransitionData> transitions;
    std::vector<int32_t> tree_index;
    std::vector<BlendTreeData> trees;
    uint32_t name = 0, path = 0, full_path = 0, tag = 0;
    uint32_t speed_param = 0xffffffffu, cycle_param = 0xffffffffu, time_param = 0xffffffffu;
    float speed = 1, cycle_offset = 0;
    bool write_defaults = true, loop = false;
};
const ser::Field kStateFields[] = {
    {"data.m_TransitionConstantArray", ser::FieldKind::Array, RADICAL_SER_OFF(StateData, transitions), nullptr, &kTransitionVec,
     true},
    {"data.m_BlendTreeConstantIndexArray", ser::FieldKind::Array, RADICAL_SER_OFF(StateData, tree_index), nullptr, &kI32Vec, true},
    {"data.m_BlendTreeConstantArray", ser::FieldKind::Array, RADICAL_SER_OFF(StateData, trees), nullptr, &kBlendTreeVec, true},
    {"data.m_NameID", ser::FieldKind::U32, RADICAL_SER_OFF(StateData, name), nullptr, nullptr, true},
    {"data.m_PathID", ser::FieldKind::U32, RADICAL_SER_OFF(StateData, path), nullptr, nullptr, true},
    {"data.m_FullPathID", ser::FieldKind::U32, RADICAL_SER_OFF(StateData, full_path), nullptr, nullptr, true},
    {"data.m_TagID", ser::FieldKind::U32, RADICAL_SER_OFF(StateData, tag), nullptr, nullptr, true},
    {"data.m_SpeedParamID", ser::FieldKind::U32, RADICAL_SER_OFF(StateData, speed_param), nullptr, nullptr, true},
    {"data.m_CycleOffsetParamID", ser::FieldKind::U32, RADICAL_SER_OFF(StateData, cycle_param), nullptr, nullptr, true},
    {"data.m_TimeParamID", ser::FieldKind::U32, RADICAL_SER_OFF(StateData, time_param), nullptr, nullptr, true},
    {"data.m_Speed", ser::FieldKind::F32, RADICAL_SER_OFF(StateData, speed), nullptr, nullptr, true},
    {"data.m_CycleOffset", ser::FieldKind::F32, RADICAL_SER_OFF(StateData, cycle_offset), nullptr, nullptr, true},
    {"data.m_WriteDefaultValues", ser::FieldKind::Bool, RADICAL_SER_OFF(StateData, write_defaults), nullptr, nullptr, true},
    {"data.m_Loop", ser::FieldKind::Bool, RADICAL_SER_OFF(StateData, loop), nullptr, nullptr, true},
};
const ser::FieldTable kStateTable = {"StateConstant", kStateFields, sizeof kStateFields / sizeof kStateFields[0]};
const ser::ArrayOps kStateVec = {&kStateTable, ser::vec_resize<std::vector<StateData>>,
                                 ser::vec_at<std::vector<StateData>>};

struct SelTransitionData {
    uint32_t destination = 0;
    std::vector<ConditionData> conditions;
};
const ser::Field kSelTransitionFields[] = {
    {"data.m_Destination", ser::FieldKind::U32, RADICAL_SER_OFF(SelTransitionData, destination)},
    {"data.m_ConditionConstantArray", ser::FieldKind::Array, RADICAL_SER_OFF(SelTransitionData, conditions), nullptr,
     &kConditionVec, true},
};
const ser::FieldTable kSelTransitionTable = {"SelectorTransitionConstant", kSelTransitionFields, 2};
const ser::ArrayOps kSelTransitionVec = {&kSelTransitionTable, ser::vec_resize<std::vector<SelTransitionData>>,
                                         ser::vec_at<std::vector<SelTransitionData>>};

struct SelectorData {
    std::vector<SelTransitionData> transitions;
    uint32_t full_path = 0;
    bool is_entry = false;
};
const ser::Field kSelectorFields[] = {
    {"data.m_TransitionConstantArray", ser::FieldKind::Array, RADICAL_SER_OFF(SelectorData, transitions), nullptr,
     &kSelTransitionVec, true},
    {"data.m_FullPathID", ser::FieldKind::U32, RADICAL_SER_OFF(SelectorData, full_path), nullptr, nullptr, true},
    {"data.m_IsEntry", ser::FieldKind::Bool, RADICAL_SER_OFF(SelectorData, is_entry), nullptr, nullptr, true},
};
const ser::FieldTable kSelectorTable = {"SelectorStateConstant", kSelectorFields, 3};
const ser::ArrayOps kSelectorVec = {&kSelectorTable, ser::vec_resize<std::vector<SelectorData>>,
                                    ser::vec_at<std::vector<SelectorData>>};

struct StateMachineData {
    std::vector<StateData> states;
    std::vector<TransitionData> any;
    std::vector<SelectorData> selectors;
    uint32_t default_state = 0;
};
const ser::Field kStateMachineFields[] = {
    {"data.m_StateConstantArray", ser::FieldKind::Array, RADICAL_SER_OFF(StateMachineData, states), nullptr, &kStateVec, true},
    {"data.m_AnyStateTransitionConstantArray", ser::FieldKind::Array, RADICAL_SER_OFF(StateMachineData, any), nullptr,
     &kTransitionVec, true},
    {"data.m_SelectorStateConstantArray", ser::FieldKind::Array, RADICAL_SER_OFF(StateMachineData, selectors), nullptr,
     &kSelectorVec, true},
    {"data.m_DefaultState", ser::FieldKind::U32, RADICAL_SER_OFF(StateMachineData, default_state), nullptr, nullptr, true},
};
const ser::FieldTable kStateMachineTable = {"StateMachineConstant", kStateMachineFields, 4};
const ser::ArrayOps kStateMachineVec = {&kStateMachineTable, ser::vec_resize<std::vector<StateMachineData>>,
                                        ser::vec_at<std::vector<StateMachineData>>};

struct MaskElement {
    uint32_t path = 0;
    float weight = 0;
};
const ser::Field kMaskFields[] = {
    {"m_PathHash", ser::FieldKind::U32, RADICAL_SER_OFF(MaskElement, path)},
    {"m_Weight", ser::FieldKind::F32, RADICAL_SER_OFF(MaskElement, weight)},
};
const ser::FieldTable kMaskTable = {"SkeletonMaskElement", kMaskFields, 2};
const ser::ArrayOps kMaskVec = {&kMaskTable, ser::vec_resize<std::vector<MaskElement>>,
                                ser::vec_at<std::vector<MaskElement>>};

struct LayerData {
    uint32_t state_machine = 0, motion_set = 0, binding = 0;
    int32_t blending = 0;
    float weight = 1;
    bool synced_timing = false;
    bool ik_pass = false;
    uint32_t body[3] = {~0u, ~0u, ~0u};
    std::vector<MaskElement> mask;
};
const ser::Field kLayerFields[] = {
    {"data.m_IKPass", ser::FieldKind::Bool, RADICAL_SER_OFF(LayerData, ik_pass), nullptr, nullptr, true},
    {"data.m_BodyMask.word0", ser::FieldKind::U32, RADICAL_SER_OFF(LayerData, body[0]), nullptr, nullptr, true},
    {"data.m_BodyMask.word1", ser::FieldKind::U32, RADICAL_SER_OFF(LayerData, body[1]), nullptr, nullptr, true},
    {"data.m_BodyMask.word2", ser::FieldKind::U32, RADICAL_SER_OFF(LayerData, body[2]), nullptr, nullptr, true},
    {"data.m_SkeletonMask.data.m_Data", ser::FieldKind::Array, RADICAL_SER_OFF(LayerData, mask), nullptr, &kMaskVec, true},
    {"data.m_StateMachineIndex", ser::FieldKind::U32, RADICAL_SER_OFF(LayerData, state_machine)},
    {"data.m_StateMachineSynchronizedLayerIndex", ser::FieldKind::U32, RADICAL_SER_OFF(LayerData, motion_set), nullptr, nullptr,
     true},
    {"data.m_Binding", ser::FieldKind::U32, RADICAL_SER_OFF(LayerData, binding), nullptr, nullptr, true},
    {"data.(int&)m_LayerBlendingMode|data.m_LayerBlendingMode", ser::FieldKind::I32, RADICAL_SER_OFF(LayerData, blending), nullptr,
     nullptr, true},
    {"data.m_DefaultWeight", ser::FieldKind::F32, RADICAL_SER_OFF(LayerData, weight), nullptr, nullptr, true},
    {"data.m_SyncedLayerAffectsTiming", ser::FieldKind::Bool, RADICAL_SER_OFF(LayerData, synced_timing), nullptr, nullptr, true},
};
const ser::FieldTable kLayerTable = {"LayerConstant", kLayerFields, sizeof kLayerFields / sizeof kLayerFields[0]};
const ser::ArrayOps kLayerVec = {&kLayerTable, ser::vec_resize<std::vector<LayerData>>,
                                 ser::vec_at<std::vector<LayerData>>};

struct ValueData {
    uint32_t id = 0, type = 0, index = 0;
};
const ser::Field kValueFields[] = {
    {"m_ID", ser::FieldKind::U32, RADICAL_SER_OFF(ValueData, id)},
    {"m_Type", ser::FieldKind::U32, RADICAL_SER_OFF(ValueData, type)},
    {"m_Index", ser::FieldKind::U32, RADICAL_SER_OFF(ValueData, index)},
};
const ser::FieldTable kValueTable = {"ValueConstant", kValueFields, 3};
const ser::ArrayOps kValueVec = {&kValueTable, ser::vec_resize<std::vector<ValueData>>,
                                 ser::vec_at<std::vector<ValueData>>};

struct TosData {
    uint32_t first = 0;
    std::string second;
};
const ser::Field kTosFields[] = {
    {"first", ser::FieldKind::U32, RADICAL_SER_OFF(TosData, first)},
    {"second", ser::FieldKind::String, RADICAL_SER_OFF(TosData, second)},
};
const ser::FieldTable kTosTable = {"pair", kTosFields, 2};
const ser::ArrayOps kTosVec = {&kTosTable, ser::vec_resize<std::vector<TosData>>, ser::vec_at<std::vector<TosData>>};

const ser::Field kBonePoseFields[] = {
    {"t", ser::FieldKind::Struct, RADICAL_SER_OFF(BonePose, t), &u::Vector3::kFields},
    {"q", ser::FieldKind::Struct, RADICAL_SER_OFF(BonePose, q), &u::Quaternion::kFields},
    {"s", ser::FieldKind::Struct, RADICAL_SER_OFF(BonePose, s), &u::Vector3::kFields},
};
const ser::FieldTable kBonePoseTable = {"BonePose", kBonePoseFields, std::size(kBonePoseFields)};
const ser::ArrayOps kBonePoseVec = {&kBonePoseTable, ser::vec_resize<std::vector<BonePose>>,
    ser::vec_at<std::vector<BonePose>>};

const ser::Field kBoneAxesFields[] = {
    {"m_PreQ", ser::FieldKind::Struct, RADICAL_SER_OFF(BoneAxes, pre), &u::Quaternion::kFields},
    {"m_PostQ", ser::FieldKind::Struct, RADICAL_SER_OFF(BoneAxes, post), &u::Quaternion::kFields},
    {"m_Sgn", ser::FieldKind::Struct, RADICAL_SER_OFF(BoneAxes, sign), &u::Vector3::kFields},
    {"m_Limit.m_Min", ser::FieldKind::Struct, RADICAL_SER_OFF(BoneAxes, min), &u::Vector3::kFields},
    {"m_Limit.m_Max", ser::FieldKind::Struct, RADICAL_SER_OFF(BoneAxes, max), &u::Vector3::kFields},
    {"m_Length", ser::FieldKind::F32, RADICAL_SER_OFF(BoneAxes, length)},
    {"m_Type", ser::FieldKind::U32, RADICAL_SER_OFF(BoneAxes, type)},
};
const ser::FieldTable kBoneAxesTable = {"BoneAxes", kBoneAxesFields, std::size(kBoneAxesFields)};
const ser::ArrayOps kBoneAxesVec = {&kBoneAxesTable, ser::vec_resize<std::vector<BoneAxes>>,
    ser::vec_at<std::vector<BoneAxes>>};

const ser::Field kSkeletonNodeFields[] = {
    {"m_ParentId", ser::FieldKind::I32, RADICAL_SER_OFF(SkeletonNode, parent)},
    {"m_AxesId", ser::FieldKind::I32, RADICAL_SER_OFF(SkeletonNode, axes)},
};
const ser::FieldTable kSkeletonNodeTable = {"SkeletonNode", kSkeletonNodeFields, std::size(kSkeletonNodeFields)};
const ser::ArrayOps kSkeletonNodeVec = {&kSkeletonNodeTable, ser::vec_resize<std::vector<SkeletonNode>>,
    ser::vec_at<std::vector<SkeletonNode>>};

const ser::Field kSkeletonFields[] = {
    {"m_Node", ser::FieldKind::Array, RADICAL_SER_OFF(Skeleton, nodes), nullptr, &kSkeletonNodeVec},
    {"m_ID", ser::FieldKind::Array, RADICAL_SER_OFF(Skeleton, ids), nullptr, &kU32Vec},
    {"m_AxesArray", ser::FieldKind::Array, RADICAL_SER_OFF(Skeleton, axes), nullptr, &kBoneAxesVec},
};
const ser::FieldTable kSkeletonTable = {"Skeleton", kSkeletonFields, std::size(kSkeletonFields)};

const ser::Field kAvatarDataFields[] = {
    {"m_AvatarSkeleton.data", ser::FieldKind::Struct, RADICAL_SER_OFF(AvatarData, skeleton), &kSkeletonTable},
    {"m_AvatarSkeletonPose.data.m_X", ser::FieldKind::Array, RADICAL_SER_OFF(AvatarData, pose), nullptr, &kBonePoseVec},
    {"m_DefaultPose.data.m_X", ser::FieldKind::Array, RADICAL_SER_OFF(AvatarData, defaults), nullptr, &kBonePoseVec},
    {"m_SkeletonNameIDArray", ser::FieldKind::Array, RADICAL_SER_OFF(AvatarData, names), nullptr, &kU32Vec},
    {"m_HumanSkeletonIndexArray", ser::FieldKind::Array, RADICAL_SER_OFF(AvatarData, to_avatar), nullptr, &kI32Vec},
    {"m_HumanSkeletonReverseIndexArray", ser::FieldKind::Array, RADICAL_SER_OFF(AvatarData, to_human), nullptr, &kI32Vec},
    {"m_RootMotionBoneIndex", ser::FieldKind::I32, RADICAL_SER_OFF(AvatarData, motion_index)},
    {"m_RootMotionBoneX", ser::FieldKind::Struct, RADICAL_SER_OFF(AvatarData, motion), &kBonePoseTable},
    {"m_Human.data.m_RootX", ser::FieldKind::Struct, RADICAL_SER_OFF(AvatarData, root), &kBonePoseTable},
    {"m_Human.data.m_Skeleton.data", ser::FieldKind::Struct, RADICAL_SER_OFF(AvatarData, human), &kSkeletonTable},
    {"m_Human.data.m_SkeletonPose.data.m_X", ser::FieldKind::Array, RADICAL_SER_OFF(AvatarData, human_pose), nullptr, &kBonePoseVec},
    {"m_Human.data.m_LeftHand.data.m_HandBoneIndex", ser::FieldKind::Array, RADICAL_SER_OFF(AvatarData, left), nullptr, &kI32Vec},
    {"m_Human.data.m_RightHand.data.m_HandBoneIndex", ser::FieldKind::Array, RADICAL_SER_OFF(AvatarData, right), nullptr, &kI32Vec},
    {"m_Human.data.m_HumanBoneIndex", ser::FieldKind::Array, RADICAL_SER_OFF(AvatarData, body), nullptr, &kI32Vec},
    {"m_Human.data.m_HumanBoneMass", ser::FieldKind::Array, RADICAL_SER_OFF(AvatarData, mass), nullptr, &kF32Vec},
    {"m_Human.data.m_Scale", ser::FieldKind::F32, RADICAL_SER_OFF(AvatarData, scale)},
    {"m_Human.data.m_ArmTwist", ser::FieldKind::F32, RADICAL_SER_OFF(AvatarData, arm_twist)},
    {"m_Human.data.m_ForeArmTwist", ser::FieldKind::F32, RADICAL_SER_OFF(AvatarData, forearm_twist)},
    {"m_Human.data.m_UpperLegTwist", ser::FieldKind::F32, RADICAL_SER_OFF(AvatarData, upper_leg_twist)},
    {"m_Human.data.m_LegTwist", ser::FieldKind::F32, RADICAL_SER_OFF(AvatarData, leg_twist)},
    {"m_Human.data.m_ArmStretch", ser::FieldKind::F32, RADICAL_SER_OFF(AvatarData, arm_stretch)},
    {"m_Human.data.m_LegStretch", ser::FieldKind::F32, RADICAL_SER_OFF(AvatarData, leg_stretch)},
    {"m_Human.data.m_FeetSpacing", ser::FieldKind::F32, RADICAL_SER_OFF(AvatarData, feet_spacing)},
    {"m_Human.data.m_HasLeftHand", ser::FieldKind::Bool, RADICAL_SER_OFF(AvatarData, has_left)},
    {"m_Human.data.m_HasRightHand", ser::FieldKind::Bool, RADICAL_SER_OFF(AvatarData, has_right)},
    {"m_Human.data.m_HasTDoF", ser::FieldKind::Bool, RADICAL_SER_OFF(AvatarData, tdof)},
};
} // namespace

const serialize::FieldTable AvatarData::fields = {"AvatarData", kAvatarDataFields, std::size(kAvatarDataFields)};

namespace {

struct AvatarRaw {
    std::string name;
    AvatarData data;
    std::vector<TosData> paths;
};
const ser::Field kAvatarFields[] = {
    {"m_Name", ser::FieldKind::String, RADICAL_SER_OFF(AvatarRaw, name)},
    {"m_Avatar", ser::FieldKind::Struct, RADICAL_SER_OFF(AvatarRaw, data), &AvatarData::fields},
    {"m_TOS", ser::FieldKind::Array, RADICAL_SER_OFF(AvatarRaw, paths), nullptr, &kTosVec},
};
const ser::FieldTable kAvatarTable = {"AvatarRaw", kAvatarFields, std::size(kAvatarFields)};

Object* load_avatar(ser::ObjectHandle h) {
    AvatarRaw raw;
    if (!assets::db().load_into(h, kAvatarTable, &raw)) return nullptr;
    for (auto* skeleton : {&raw.data.skeleton, &raw.data.human}) {
        for (auto& axes : skeleton->axes) {
            if (!finite_rotation(axes.pre)) axes.pre = {0,0,0,1};
            if (!finite_rotation(axes.post)) axes.post = {0,0,0,1};
            if (!finite_vector(axes.sign)) axes.sign = {1,1,1};
            if (!finite_vector(axes.min)) axes.min = {};
            if (!finite_vector(axes.max)) axes.max = {};
            if (!std::isfinite(axes.length)) axes.length = 0;
        }
    }
    for (float& mass : raw.data.mass) if (!std::isfinite(mass)) mass = 0;
    auto* avatar = new Avatar();
    avatar->name = raw.name;
    avatar->data = std::move(raw.data);
    for (auto& entry : raw.paths) avatar->paths.emplace_back(entry.first, std::move(entry.second));
    assets::adopt(h, avatar);
    return avatar;
}

struct AvatarMaskRaw {
    std::string name;
    std::vector<uint32_t> mask;
    std::vector<AvatarMask::Element> elements;
};
const ser::Field kAvatarMaskElementFields[] = {
    {"m_Path", ser::FieldKind::String, RADICAL_SER_OFF(AvatarMask::Element, path)},
    {"m_Weight", ser::FieldKind::F32, RADICAL_SER_OFF(AvatarMask::Element, weight)},
};
const ser::FieldTable kAvatarMaskElementTable = {"AvatarMask::Element", kAvatarMaskElementFields, std::size(kAvatarMaskElementFields)};
const ser::ArrayOps kAvatarMaskElementVec = {&kAvatarMaskElementTable, ser::vec_resize<std::vector<AvatarMask::Element>>,
    ser::vec_at<std::vector<AvatarMask::Element>>};

const ser::Field kAvatarMaskFields[] = {
    {"m_Name", ser::FieldKind::String, RADICAL_SER_OFF(AvatarMaskRaw, name)},
    {"m_Mask", ser::FieldKind::Array, RADICAL_SER_OFF(AvatarMaskRaw, mask), nullptr, &kU32Vec},
    {"m_Elements", ser::FieldKind::Array, RADICAL_SER_OFF(AvatarMaskRaw, elements), nullptr, &kAvatarMaskElementVec},
};
const ser::FieldTable kAvatarMaskTable = {"AvatarMaskRaw", kAvatarMaskFields, std::size(kAvatarMaskFields)};

Object* load_avatar_mask(ser::ObjectHandle h) {
    AvatarMaskRaw raw;
    if (!assets::db().load_into(h, kAvatarMaskTable, &raw)) return nullptr;
    auto* mask = new AvatarMask();
    mask->name = raw.name;
    mask->mask = std::move(raw.mask);
    mask->elements = std::move(raw.elements);
    assets::adopt(h, mask);
    return mask;
}

struct ControllerRaw {
    std::string name;
    std::vector<LayerData> layers;
    std::vector<StateMachineData> machines;
    std::vector<ValueData> values;
    std::vector<float> float_values;
    std::vector<int32_t> int_values;
    std::vector<uint8_t> bool_values;
    std::vector<TosData> tos;
    std::vector<u::PPtr> clips;
    std::vector<u::PPtr> behaviours;
};
const ser::Field kControllerFields[] = {
    {"m_Name", ser::FieldKind::String, RADICAL_SER_OFF(ControllerRaw, name)},
    {"m_Controller.m_LayerArray", ser::FieldKind::Array, RADICAL_SER_OFF(ControllerRaw, layers), nullptr, &kLayerVec, true},
    {"m_Controller.m_StateMachineArray", ser::FieldKind::Array, RADICAL_SER_OFF(ControllerRaw, machines), nullptr,
     &kStateMachineVec, true},
    {"m_Controller.m_Values.data.m_ValueArray", ser::FieldKind::Array, RADICAL_SER_OFF(ControllerRaw, values), nullptr, &kValueVec,
     true},
    {"m_Controller.m_DefaultValues.data.m_FloatValues", ser::FieldKind::Array, RADICAL_SER_OFF(ControllerRaw, float_values),
     nullptr, &kF32Vec, true},
    {"m_Controller.m_DefaultValues.data.m_IntValues", ser::FieldKind::Array, RADICAL_SER_OFF(ControllerRaw, int_values), nullptr,
     &kI32Vec, true},
    {"m_Controller.m_DefaultValues.data.m_BoolValues", ser::FieldKind::Array, RADICAL_SER_OFF(ControllerRaw, bool_values), nullptr,
     &kU8Vec, true},
    {"m_TOS", ser::FieldKind::Array, RADICAL_SER_OFF(ControllerRaw, tos), nullptr, &kTosVec, true},
    {"m_AnimationClips", ser::FieldKind::Array, RADICAL_SER_OFF(ControllerRaw, clips), nullptr, &kPPtrVec, true},
    {"m_StateMachineBehaviours", ser::FieldKind::Array, RADICAL_SER_OFF(ControllerRaw, behaviours), nullptr, &kPPtrVec, true},
};
const ser::FieldTable kControllerTable = {"AnimatorController", kControllerFields,
                                          sizeof kControllerFields / sizeof kControllerFields[0]};

std::vector<Condition> conditions_of(const std::vector<ConditionData>& v) {
    std::vector<Condition> out;
    out.reserve(v.size());
    for (const ConditionData& c : v) out.push_back({c.mode, c.event, c.threshold, c.exit_time});
    return out;
}

Transition transition_of(const TransitionData& t) {
    Transition x;
    x.conditions = conditions_of(t.conditions);
    x.destination = t.destination;
    x.full_path_hash = t.full_path;
    x.name_hash = t.id;
    x.user_name_hash = t.user_id;
    x.duration = t.duration;
    x.offset = t.offset;
    x.exit_time = t.exit_time;
    x.has_exit_time = t.has_exit_time;
    x.fixed_duration = t.fixed_duration;
    x.interruption = t.interruption;
    x.ordered_interruption = t.ordered;
    x.can_transition_to_self = t.to_self;
    return x;
}

// Keep only the bands Unity selected. Its square tables include unused entries (even NaNs on the diagonal).
void load_freeform(const BlendNodeData& n, BlendNode& node) {
    const size_t k = n.children.size();
    const bool directional = n.type == kBlendFreeformDirectional2D;
    if ((!directional && n.type != kBlendFreeformCartesian2D) || !k || n.positions.size() != k ||
        n.neighbors.size() != k || (directional && n.magnitudes.size() != k) ||
        n.pair_vectors.size() != uint64_t(k) * k || n.pair_inverses.size() != n.pair_vectors.size()) return;
    node.freeform.resize(k);
    for (size_t i = 0; i < k; ++i) {
        FreeformChild& child = node.freeform[i];
        if (directional) child.radius = n.magnitudes[i];
        child.bands.reserve(n.neighbors[i].size());
        for (uint32_t j : n.neighbors[i]) {
            if (j >= k || j == i) continue;
            const size_t pair = j * k + i;  // row j, column i points from i to j
            child.bands.push_back({j, n.pair_vectors[pair], n.pair_inverses[pair]});
        }
    }
}

Object* load_animator_controller(ser::ObjectHandle h) {
    ControllerRaw r;
    if (!assets::db().load_into(h, kControllerTable, &r)) return nullptr;
    auto* ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
    ctrl->name = r.name;
    assets::adopt(h, ctrl);
    ctrl->clips.reserve(r.clips.size());
    for (const u::PPtr& p : r.clips) ctrl->clips.push_back(fast_object_cast<AnimationClip>(assets::load(h.file, p)));

    auto d = std::make_shared<ControllerData>();
    for (const u::PPtr& p : r.behaviours) {
        auto* mb = fast_object_cast<MonoBehaviour>(assets::load(h.file, p));
        if (mb && !mb->game_object) d->behaviour_ids.push_back(mb->instance_id);
    }
    for (TosData& t : r.tos) d->names.emplace(t.first, std::move(t.second));
    for (const ValueData& v : r.values) {
        Parameter p;
        p.hash = v.id;
        p.type = v.type;
        if (v.type == kParamFloat && v.index < r.float_values.size()) p.default_float = r.float_values[v.index];
        if (v.type == kParamInt && v.index < r.int_values.size()) p.default_int = r.int_values[v.index];
        if ((v.type == kParamBool || v.type == kParamTrigger) && v.index < r.bool_values.size())
            p.default_bool = r.bool_values[v.index] != 0;
        d->parameters.push_back(p);
    }
    for (const LayerData& l : r.layers) {
        Layer x;
        x.state_machine = l.state_machine;
        x.motion_set = l.motion_set;
        x.name_hash = l.binding;
        x.blending = l.blending;
        x.default_weight = d->layers.empty() ? 1.0f : l.weight;  // the base layer always weighs 1
        x.synced_affects_timing = l.synced_timing;
        x.ik_pass = l.ik_pass;
        std::copy_n(l.body, 3, x.body_mask);
        if (!l.mask.empty()) {
            auto& active = x.skeleton_mask.emplace();
            for (const auto& element : l.mask)
                if (element.weight > 0) active.push_back(element.path);
            std::sort(active.begin(), active.end());
        }
        d->layers.push_back(std::move(x));
    }
    for (const StateMachineData& m : r.machines) {
        StateMachine sm;
        sm.default_state = m.default_state;
        for (const StateData& s : m.states) {
            State st;
            st.name_hash = s.name;
            st.path_hash = s.path;
            st.full_path_hash = s.full_path;
            st.tag_hash = s.tag;
            st.speed_param = s.speed_param;
            st.time_param = s.time_param;
            st.cycle_offset_param = s.cycle_param;
            st.speed = s.speed;
            st.cycle_offset = s.cycle_offset;
            st.loop = s.loop;
            st.write_defaults = s.write_defaults;
            st.blend_tree_index = s.tree_index;
            for (const BlendTreeData& t : s.trees) {
                BlendTree bt;
                for (const BlendNodeData& n : t.nodes) {
                    BlendNode bn;
                    bn.type = n.type;
                    bn.param_x = n.event_x;
                    bn.param_y = n.event_y;
                    bn.children = n.children;
                    bn.thresholds = n.thresholds;
                    bn.positions = n.positions;
                    load_freeform(n, bn);
                    bn.direct_params = n.direct;
                    bn.clip_index = n.clip_id;
                    bn.duration = n.duration;
                    bn.cycle_offset = n.cycle_offset;
                    bt.nodes.push_back(std::move(bn));
                }
                st.blend_trees.push_back(std::move(bt));
            }
            for (const TransitionData& t : s.transitions) st.transitions.push_back(transition_of(t));
            sm.states.push_back(std::move(st));
        }
        for (const TransitionData& t : m.any) sm.any_state.push_back(transition_of(t));
        for (const SelectorData& s : m.selectors) {
            Selector sel;
            sel.full_path_hash = s.full_path;
            sel.is_entry = s.is_entry;
            for (const SelTransitionData& t : s.transitions)
                sel.transitions.push_back({t.destination, conditions_of(t.conditions)});
            sm.selectors.push_back(std::move(sel));
        }
        d->state_machines.push_back(std::move(sm));
    }
    d->finalize();
    ctrl->data = std::move(d);
    return ctrl;
}

struct OverrideData {
    u::PPtr original, replacement;
};
const ser::Field kOverrideFields[] = {
    {"m_OriginalClip", ser::FieldKind::Struct, RADICAL_SER_OFF(OverrideData, original), &u::PPtr::kFields},
    {"m_OverrideClip", ser::FieldKind::Struct, RADICAL_SER_OFF(OverrideData, replacement), &u::PPtr::kFields},
};
const ser::FieldTable kOverrideTable = {"AnimationClipOverride", kOverrideFields, 2};
const ser::ArrayOps kOverrideVec = {&kOverrideTable, ser::vec_resize<std::vector<OverrideData>>,
                                    ser::vec_at<std::vector<OverrideData>>};

struct OverrideControllerRaw {
    std::string name;
    u::PPtr controller;
    std::vector<OverrideData> clips;
};
const ser::Field kOverrideControllerFields[] = {
    {"m_Name", ser::FieldKind::String, RADICAL_SER_OFF(OverrideControllerRaw, name)},
    {"m_Controller", ser::FieldKind::Struct, RADICAL_SER_OFF(OverrideControllerRaw, controller), &u::PPtr::kFields, nullptr, true},
    {"m_Clips", ser::FieldKind::Array, RADICAL_SER_OFF(OverrideControllerRaw, clips), nullptr, &kOverrideVec, true},
};
const ser::FieldTable kOverrideControllerTable = {"AnimatorOverrideController", kOverrideControllerFields, 3};

Object* load_animator_override_controller(ser::ObjectHandle h) {
    OverrideControllerRaw r;
    if (!assets::db().load_into(h, kOverrideControllerTable, &r)) return nullptr;
    auto* ctrl = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
    ctrl->name = std::move(r.name);
    assets::adopt(h, ctrl);
    ctrl->base_controller = fast_object_cast<RuntimeAnimatorController>(assets::load(h.file, r.controller));
    ctrl->overrides.reserve(r.clips.size());
    for (const OverrideData& ov : r.clips) {
        auto* orig = fast_object_cast<AnimationClip>(assets::load(h.file, ov.original));
        auto* repl = fast_object_cast<AnimationClip>(assets::load(h.file, ov.replacement));
        if (orig && repl) ctrl->overrides.push_back({orig, repl});
    }
    return ctrl;
}

const bool g_registered =
    (assets::register_factory(ClassID::Avatar, load_avatar),
     assets::register_factory(ClassID::AvatarMask, load_avatar_mask),
     assets::register_factory(ClassID::AnimationClip, load_animation_clip),
     assets::register_factory(ClassID::AnimatorController, load_animator_controller),
     assets::register_factory(ClassID::AnimatorOverrideController, load_animator_override_controller), true);

}  // namespace

void ControllerData::finalize() {
    param_hash_table.clear();
    param_hash_built_count = parameters.size();
    param_hash_mask = 0;
    param_hash_shift = 0;
    if (!parameters.empty()) {
        uint32_t bits = 2;  // min capacity 4
        while ((size_t(1) << bits) < parameters.size() * 2) bits++;
        const size_t cap = size_t(1) << bits;
        param_hash_table.assign(cap, ParamHashEntry{0, -1});
        param_hash_mask = uint32_t(cap - 1);
        param_hash_shift = uint8_t(32u - bits);
        for (size_t i = 0; i < parameters.size(); i++) {
            const uint32_t h = parameters[i].hash;
            uint32_t slot = uint32_t((uint32_t(h * 2654435761u)) >> param_hash_shift) & param_hash_mask;
            for (;;) {
                ParamHashEntry& e = param_hash_table[slot];
                if (e.index < 0) {
                    e.hash = h;
                    e.index = int32_t(i);
                    break;
                }
                if (e.hash == h) break;  // preserve first-match semantics on duplicate hash
                slot = (slot + 1u) & param_hash_mask;
            }
        }
    }
    auto resolve_conds = [&](std::vector<Condition>& cs) -> bool {
        bool has_time = false;
        for (Condition& c : cs) {
            if (c.mode == kExitTime) {
                c.param_index = -1;
                has_time = true;
            } else {
                c.param_index = parameter_index(c.param);
            }
        }
        return has_time;
    };
    for (StateMachine& sm : state_machines) {
        sm.any_time_indices.clear();
        sm.selectors_have_exit_time = false;
        for (size_t ti = 0; ti < sm.any_state.size(); ++ti) {
            Transition& t = sm.any_state[ti];
            const bool cond_time = resolve_conds(t.conditions);
            if (t.has_exit_time || cond_time) sm.any_time_indices.push_back(uint32_t(ti));
        }
        for (Selector& sel : sm.selectors) {
            for (SelectorTransition& t : sel.transitions) {
                if (resolve_conds(t.conditions)) sm.selectors_have_exit_time = true;
            }
        }
        for (State& st : sm.states) {
            st.speed_param_index =
                (st.speed_param != 0xffffffffu && st.speed_param != 0) ? parameter_index(st.speed_param) : -1;
            st.time_param_index =
                (st.time_param != 0xffffffffu && st.time_param != 0) ? parameter_index(st.time_param) : -1;
            st.cycle_offset_param_index =
                (st.cycle_offset_param != 0xffffffffu && st.cycle_offset_param != 0)
                    ? parameter_index(st.cycle_offset_param)
                    : -1;
            st.time_trans_indices.clear();
            for (size_t ti = 0; ti < st.transitions.size(); ++ti) {
                Transition& t = st.transitions[ti];
                const bool cond_time = resolve_conds(t.conditions);
                if (t.has_exit_time || cond_time) st.time_trans_indices.push_back(uint32_t(ti));
            }
            for (BlendTree& bt : st.blend_trees) {
                for (BlendNode& bn : bt.nodes) {
                    bn.param_x_index = (bn.param_x != 0xffffffffu) ? parameter_index(bn.param_x) : -1;
                    bn.param_y_index = (bn.param_y != 0xffffffffu) ? parameter_index(bn.param_y) : -1;
                    if (bn.type == kBlendSimpleDirectional2D && !bn.positions.empty()) {
                        const size_t k = bn.positions.size();
                        int32_t center = -1;
                        bn.simple2d_angles.resize(k);
                        for (size_t i = 0; i < k; ++i) {
                            const Vector2& pos = bn.positions[i];
                            if (std::fabs(pos.x) < 1e-5f && std::fabs(pos.y) < 1e-5f) center = int32_t(i);
                            bn.simple2d_angles[i] = detmath::atan2(pos.y, pos.x);
                        }
                        bn.simple2d_center = center;
                    } else {
                        bn.simple2d_angles.clear();
                        bn.simple2d_center = -2;
                    }
                }
            }
        }
    }
    // `hold`/`wrote` are only read by rest_value() when base_wd < 1.0f, which can only happen if
    // layer 0's state machine contains a state with write_defaults == false.
    bool base_all_wd = true;
    if (!layers.empty() && layers[0].state_machine < state_machines.size()) {
        for (const State& st : state_machines[layers[0].state_machine].states) {
            if (!st.write_defaults) {
                base_all_wd = false;
                break;
            }
        }
    }
    needs_hold_tracking = !base_all_wd;
    finalized = true;
}

bool ClipData::read_human_rotation(size_t bi, const float* dynamic, float phase, float* out) const {
    if (human_rotations.empty()) return false;
    const auto& group = human_rotations[bindings[bi].attribute / 7 - 1];
    if (group.first != int32_t(bi)) return false;  // Accumulate the whole quaternion exactly once.
    const uint32_t base = streamed_count + dense_count;
    for (int k = 0; k < 4; ++k) {
        const int32_t i = group.binding[k];
        out[k] = k == 3 ? 1.f : 0.f;
        if (i < 0) continue;
        const auto curve = bindings[i].first_curve;
        const float v = curve < base ? dynamic[curve] : constants[curve-base];
        if (std::isfinite(v)) out[k] = v;
    }
    if (phase && bi < loop_deltas.size()) {
        const auto& d = loop_deltas[bi];
        if (d.x || d.y || d.z) {
            const auto q = Quaternion{out[0], out[1], out[2], out[3]} * Quaternion{phase*d.x, phase*d.y, phase*d.z, d.w};
            out[0] = q.x, out[1] = q.y, out[2] = q.z, out[3] = q.w;
        }
    }
    normalize_quat(out);
    return true;
}

void ClipData::ensure_meta() const {
    std::fill_n(motion_curves, 7, -1);
    human_rotations.clear();
    const uint32_t const_base = streamed_count + dense_count;
    auto constant_euler = [&](const Binding& b) {
        return !b.is_pptr && b.type_id == 4 && b.attribute == kTransformEuler && b.curves == 3 &&
               b.first_curve >= const_base && constants.size() >= 3 && b.first_curve - const_base <= constants.size() - 3;
    };
    size_t euler_count = 0;
    for (size_t i = 0; i < bindings.size(); ++i) {
        const Binding& b = bindings[i];
        if (constant_euler(b)) ++euler_count;
        if (b.type_id != int32_t(ClassID::Animator) || b.custom_type != kCustomAnimatorMuscle ||
            b.is_pptr || b.is_int || b.path) continue;
        if (b.attribute < 7) motion_curves[b.attribute] = int32_t(b.first_curve);
        if (!human_quaternion(b.attribute)) continue;
        if (human_rotations.empty()) human_rotations.resize(5);
        auto& group = human_rotations[b.attribute / 7 - 1];
        if (group.first < 0) group.first = int32_t(i);
        group.binding[b.attribute % 7 - 3] = int32_t(i);
    }
    all_const_quats_unit = true;
    has_duplicate_slot_keys = false;
    const uint32_t total = const_base + uint32_t(constants.size());
    const float* cdata = constants.data();
    const size_t nbind = bindings.size();
    constant_eulers.clear();
    constant_eulers.reserve(euler_count);
    euler_index.assign(euler_count ? nbind : 0, UINT32_MAX);
    for (size_t i = 0; i < nbind; ++i) {
        const Binding& b = bindings[i];
        if (b.is_pptr || b.type_id != 4) continue;
        if (constant_euler(b)) {
            const float* src = cdata + (b.first_curve - const_base);
            const Quaternion q = euler_to_quat(b.custom_type, src[0], src[1], src[2]);
            euler_index[i] = uint32_t(constant_eulers.size());
            constant_eulers.push_back({{q.x, q.y, q.z, q.w}, {q.x, q.y, q.z, q.w}});
            normalize_quat(constant_eulers.back().normalized);
        }
        if (all_const_quats_unit && b.attribute == kTransformRotation && b.curves == 4) {
            if (b.first_curve >= const_base && b.first_curve + 4u <= total) {
                const uint32_t ci = b.first_curve - const_base;
                const float x = cdata[ci], y = cdata[ci + 1], z = cdata[ci + 2], w = cdata[ci + 3];
                const float len2 = x * x + y * y + z * z + w * w;
                if (!(std::fabs(len2 - 1.0f) <= 2e-6f)) {
                    all_const_quats_unit = false;
                }
            }
        }
    }
    if (nbind > 1) {
        struct Key {
            uint32_t path;
            uint32_t attr;
            int32_t type_id;
            uint8_t custom_type;
            bool operator<(const Key& o) const {
                if (path != o.path) return path < o.path;
                if (attr != o.attr) return attr < o.attr;
                if (type_id != o.type_id) return type_id < o.type_id;
                return custom_type < o.custom_type;
            }
            bool operator==(const Key& o) const {
                return path == o.path && attr == o.attr && type_id == o.type_id && custom_type == o.custom_type;
            }
        };
        std::vector<Key> keys;
        keys.reserve(nbind);
        for (const Binding& b : bindings) {
            const uint32_t cattr =
                (b.type_id == 4 && (b.attribute == kTransformRotation || b.attribute == kTransformEuler))
                    ? uint32_t(kTransformRotation)
                    : b.attribute;
            // Match resolve_binding_slot: rotation order affects sampling, not slot identity.
            const bool trs = b.type_id == 4 && b.custom_type != kCustomRectTransform &&
                             b.attribute >= kTransformPosition && b.attribute <= kTransformEuler;
            keys.push_back({b.path, cattr, b.type_id, trs ? uint8_t(0) : b.custom_type});
        }
        std::sort(keys.begin(), keys.end());
        for (size_t i = 1; i < keys.size(); ++i) {
            if (keys[i] == keys[i - 1]) {
                has_duplicate_slot_keys = true;
                break;
            }
        }
    }
    meta_ready = true;
}

Object* ClipData::resolve(int32_t file_id, int64_t path_id) const {
    if (!file || path_id == 0) return nullptr;
    u::PPtr p;
    p.file_id = file_id;
    p.path_id = path_id;
    return assets::load(file, p);
}

Object* ClipData::resolve_pptr(int32_t index) const {
    if (index < 0 || size_t(index) >= pptrs.size()) return nullptr;
    const size_t idx = size_t(index);
#if defined(__GNUC__) || defined(__clang__)
    if (idx < pptr_resolved.size() && __atomic_load_n(&pptr_resolved[idx], __ATOMIC_ACQUIRE) != 0) {
        const int32_t id = pptr_ids[idx];
        return id ? find_object(id) : nullptr;
    }
#endif
    {
        std::lock_guard<platform::Mutex> lock(resolve_mutex);
        if (pptr_resolved[idx]) {
            const int32_t id = pptr_ids[idx];
            return id ? find_object(id) : nullptr;
        }
    }
    Object* o = resolve(pptrs[idx].file_id, pptrs[idx].path_id);
    std::lock_guard<platform::Mutex> lock(resolve_mutex);
    if (!pptr_resolved[idx]) {
        pptr_ids[idx] = o ? o->instance_id : 0;
#if defined(__GNUC__) || defined(__clang__)
        __atomic_store_n(&pptr_resolved[idx], uint8_t(1), __ATOMIC_RELEASE);
#else
        pptr_resolved[idx] = 1;
#endif
    } else {
        const int32_t id = pptr_ids[idx];
        return id ? find_object(id) : nullptr;
    }
    return o;
}

Object* ClipData::resolve_pptr_fast(int32_t index, uint64_t flush_epoch, int32_t* out_id) const {
    if (out_id) *out_id = 0;
    if (index < 0 || size_t(index) >= pptrs.size()) return nullptr;
    const size_t idx = size_t(index);
    if (flush_epoch != 0 && idx < pptr_ptrs.size()) {
        Object* o = pptr_ptrs[idx];
        if (o && pptr_epochs[idx] == flush_epoch && !o->destroyed && !o->destroying &&
            idx < pptr_ids.size() && o->instance_id == pptr_ids[idx]) {
            if (out_id) *out_id = pptr_ids[idx];
            return o;
        }
    }
    Object* o = resolve_pptr(index);
    if (!o || o->destroying) {
        if (idx < pptr_ptrs.size()) pptr_ptrs[idx] = nullptr;
        return nullptr;
    }
    if (flush_epoch != 0) {
        if (pptr_ptrs.size() < pptrs.size()) {
            pptr_ptrs.resize(pptrs.size(), nullptr);
            pptr_epochs.resize(pptrs.size(), 0);
        }
        pptr_ptrs[idx] = o;
        pptr_epochs[idx] = flush_epoch;
    }
    if (out_id) *out_id = o->instance_id;
    return o;
}

Il2CppClass* ClipData::resolve_binding_script(size_t binding_index) const {
    if (binding_index >= bindings.size()) return nullptr;
    {
        std::lock_guard<platform::Mutex> lock(resolve_mutex);
        if (binding_index < binding_script_resolved.size() && binding_script_resolved[binding_index]) {
            return binding_scripts[binding_index];
        }
    }
    const Binding& b = bindings[binding_index];
    Object* so = resolve(b.script_file_id, b.script_path_id);
    auto* script = fast_object_cast<MonoScript>(so);
    Il2CppClass* sk = script ? script->script_class : nullptr;
    std::lock_guard<platform::Mutex> lock(resolve_mutex);
    if (binding_scripts.size() < bindings.size()) {
        binding_scripts.resize(bindings.size(), nullptr);
        binding_script_resolved.resize(bindings.size(), 0);
    }
    if (!binding_script_resolved[binding_index]) {
        if (sk) {
            binding_scripts[binding_index] = sk;
            binding_script_resolved[binding_index] = 1;
        }
        return sk;
    }
    return binding_scripts[binding_index];
}

static bool rotation_binding(const Binding& b) {
    return b.curves == 4 || (b.curves == 3 && b.attribute == kTransformEuler);
}

void ClipData::prepare_loop_pose(const std::vector<CurveEndpoints>& endpoints) {
    loop_deltas.clear();
    if (!loop_time || !(stop > start) || endpoints.size() != curve_count()) return;

    // Unity stores the original endpoints in curve order, even for resampled or compressed tracks.
    loop_deltas.resize(bindings.size());
    // RootQ and GoalQ are serialized as separate scalar endpoints.
    CurveEndpoints human_q[5][4]{};
    for (auto& q : human_q) q[3] = {1, 1};
    auto is_human_q = [](const Binding& b) {
        return b.type_id == int32_t(ClassID::Animator) && b.custom_type == kCustomAnimatorMuscle &&
               !b.path && !b.is_int && !b.is_pptr && human_quaternion(b.attribute);
    };
    for (const auto& b : bindings)
        if (is_human_q(b)) human_q[b.attribute / 7 - 1][b.attribute % 7 - 3] = endpoints[b.first_curve];
    for (size_t i = 0; i < bindings.size(); ++i) {
        const Binding& b = bindings[i];
        if (b.is_pptr || b.is_int) continue;
        const CurveEndpoints* c = endpoints.data() + b.first_curve;
        const bool human = is_human_q(b);
        if (human) c = human_q[b.attribute / 7 - 1];
        if (human || rotation_binding(b)) {
            if (std::all_of(c, c + (human ? 4 : b.curves), [](CurveEndpoints v) { return v.start == v.stop; })) continue;
            Quaternion first, last;
            if (human || b.curves == 4) {
                first = {c[0].start, c[1].start, c[2].start, c[3].start};
                last = {c[0].stop, c[1].stop, c[2].stop, c[3].stop};
            } else {
                first = euler_to_quat(b.custom_type, c[0].start, c[1].start, c[2].start);
                last = euler_to_quat(b.custom_type, c[0].stop, c[1].stop, c[2].stop);
            }
            const Quaternion q = unity_math::inverse(last) * first;
            loop_deltas[i] = {q.x, q.y, q.z, q.w};
        } else {
            Vector4& d = loop_deltas[i];
            d.x = c[0].start - c[0].stop;
            if (b.curves == 3) {
                d.y = c[1].start - c[1].stop;
                d.z = c[2].start - c[2].stop;
            }
        }
    }
}

void ClipData::apply_loop_pose(size_t binding, float phase, float* value) const {
    const Vector4& d = loop_deltas[binding];
    if (d.x == 0 && d.y == 0 && d.z == 0) return;  // unchanged or discrete
    const Binding& b = bindings[binding];
    if (rotation_binding(b)) {
        // Unity scales only the vector part of the relative rotation, leaving w fixed.
        const Quaternion q{value[0], value[1], value[2], value[3]};
        const Quaternion r = unity_math::qnormalize(q * Quaternion{phase * d.x, phase * d.y, phase * d.z, d.w});
        value[0] = r.x, value[1] = r.y, value[2] = r.z, value[3] = r.w;
    } else {
        value[0] += phase * d.x;
        if (b.curves == 3) {
            value[1] += phase * d.y;
            value[2] += phase * d.z;
        }
    }
}

void ClipData::normalize_streamed_sentinels() {
    streamed_branchless = false;
    if (streamed_count == 0 || seg_begin.size() < size_t(streamed_count) + 1u) {
        streamed_branchless = true;
        return;
    }
    bool all_ok = true;
    for (uint32_t c = 0; c < streamed_count; ++c) {
        const uint32_t b = seg_begin[c];
        const uint32_t e = seg_begin[c + 1];
        if (b >= e || e > segs.size()) continue;
        // find_streamed_segment(), sample_curve(), and valid_lo/valid_hi never compare against segs[b].time.
        // Normalizing a leading -FLT_MAX/+inf sentinel at segs[b] to a constant {0, 0, 0, 0, d} segment
        // preserves exact evaluation for all finite t while eliminating the per-curve sentinel branch.
        Segment& first = segs[b];
        if (!(first.time > -1e30f) || first.time > 1e30f) {
            first = {0.0f, 0.0f, 0.0f, 0.0f, first.d};
        }
        if (all_ok) {
            for (uint32_t k = b; k < e; ++k) {
                const float st = segs[k].time;
                if (!(st > -1e30f) || st > 1e30f) {
                    all_ok = false;
                    break;
                }
            }
        }
    }
    streamed_branchless = all_ok;
}

float ClipData::sample_curve(uint32_t curve, float t) const {
    if (curve < streamed_count) {
        const uint32_t b = seg_begin[curve], e = seg_begin[curve + 1];
        if (b == e) return 0.0f;
        // The last segment that starts at or before t (the first one starts at -FLT_MAX, or 0 once normalized).
        uint32_t lo = b, hi = e;
        while (hi - lo > 1) {
            const uint32_t mid = (lo + hi) / 2;
            if (segs[mid].time <= t) lo = mid;
            else hi = mid;
        }
        const Segment& s = segs[lo];
        if (!std::isfinite(s.time) || s.time < -1e30f ||
            (!std::isfinite(t) && s.a == 0.0f && s.b == 0.0f && s.c == 0.0f)) {
            return s.d;
        }
        const float dt = t - s.time;
        return ((s.a * dt + s.b) * dt + s.c) * dt + s.d;
    }
    curve -= streamed_count;
    if (curve < dense_count) {
        if (dense_frames <= 0) return 0.0f;
        float f = (t - dense_begin) * dense_rate;
        if (!(f > 0.0f)) f = 0.0f;
        const float last = float(dense_frames - 1);
        if (f > last) f = last;
        const int32_t i0 = int32_t(f);
        const int32_t i1 = std::min(i0 + 1, dense_frames - 1);
        const float w = f - float(i0);
        const float v0 = dense[size_t(i0) * dense_count + curve], v1 = dense[size_t(i1) * dense_count + curve];
        return v0 + (v1 - v0) * w;
    }
    curve -= dense_count;
    return curve < constants.size() ? constants[curve] : 0.0f;
}

namespace {

// Returns the last segment index in [b, e) with seg_data[idx].time <= t (or b if none).
// Uses a 16-bit per-curve last-segment cursor hint for O(1) steady/forward playback, falling back
// to exact binary search on [b, e) so results are bit-exact for all timestamps (including duplicates and NaN).
inline uint32_t find_streamed_segment(const Segment* seg_data, uint32_t b, uint32_t e, float t, uint16_t* cursor) {
    const uint32_t count = e - b;
    if (count <= 1) return b;
    if (count == 2) return seg_data[b + 1].time <= t ? (b + 1) : b;
    if (cursor) {
        const uint32_t h = *cursor;
        if (h < count) {
            const uint32_t c = b + h;
            if (c == b || seg_data[c].time <= t) {
                if (c + 1 == e || !(seg_data[c + 1].time <= t)) return c;
                if (c + 2 == e || !(seg_data[c + 2].time <= t)) {
                    const uint32_t next = h + 1;
                    if (next <= 0xffffu) *cursor = uint16_t(next);
                    return c + 1;
                }
            }
        }
    }
    uint32_t lo = b, hi = e;
    while (hi - lo > 1) {
        const uint32_t mid = (lo + hi) >> 1;
        if (seg_data[mid].time <= t) lo = mid;
        else hi = mid;
    }
    if (cursor) {
        const uint32_t off = lo - b;
        *cursor = uint16_t(off <= 0xffffu ? off : 0xffffu);
    }
    return lo;
}

// Evaluates contiguous SoA cubics [0, len) via Horner's method with bit-exact float32 rounding.
inline void eval_horner_soa(float t, const float* st, const float* sa, const float* sb, const float* sc,
                            const float* sd, float* out, uint32_t len) {
    uint32_t i = 0;
#if defined(__ARM_NEON)
    const float32x4_t vt = vdupq_n_f32(t);
    for (; i + 4u <= len; i += 4u) {
        const float32x4_t vdt = vsubq_f32(vt, vld1q_f32(st + i));
        // Explicit mul+add (never FMA) to guarantee bit-exact IEEE-754 float32 parity with scalar Horner.
        float32x4_t vr = vaddq_f32(vmulq_f32(vld1q_f32(sa + i), vdt), vld1q_f32(sb + i));
        vr = vaddq_f32(vmulq_f32(vr, vdt), vld1q_f32(sc + i));
        vr = vaddq_f32(vmulq_f32(vr, vdt), vld1q_f32(sd + i));
        vst1q_f32(out + i, vr);
    }
#endif
    for (; i < len; ++i) {
        const float dt = t - st[i];
        out[i] = ((sa[i] * dt + sb[i]) * dt + sc[i]) * dt + sd[i];
    }
}

inline void eval_horner_soa_indexed(float t, const float* st, const float* sa, const float* sb, const float* sc,
                                    const float* sd, const uint32_t* ids, float* out, uint32_t len) {
    uint32_t k = 0;
#if defined(__ARM_NEON)
    const float32x4_t vt = vdupq_n_f32(t);
    for (; k + 4u <= len; k += 4u) {
        const float32x4_t vdt = vsubq_f32(vt, vld1q_f32(st + k));
        float32x4_t vr = vaddq_f32(vmulq_f32(vld1q_f32(sa + k), vdt), vld1q_f32(sb + k));
        vr = vaddq_f32(vmulq_f32(vr, vdt), vld1q_f32(sc + k));
        vr = vaddq_f32(vmulq_f32(vr, vdt), vld1q_f32(sd + k));
        vst1q_lane_f32(out + ids[k + 0u], vr, 0);
        vst1q_lane_f32(out + ids[k + 1u], vr, 1);
        vst1q_lane_f32(out + ids[k + 2u], vr, 2);
        vst1q_lane_f32(out + ids[k + 3u], vr, 3);
    }
#endif
    for (; k < len; ++k) {
        const float dt = t - st[k];
        out[ids[k]] = ((sa[k] * dt + sb[k]) * dt + sc[k]) * dt + sd[k];
    }
}

}  // namespace

void ClipData::sample_dynamic(float t, float* out, StreamedCursor* cursor) const {
    // 1. Streamed curves: continuous [0, cont_end), then discrete [cont_end, streamed_count).
    const Segment* seg_data = segs.data();
    const uint32_t* sb = seg_begin.data();
    const uint32_t cont_end = continuous_streamed_count < streamed_count ? continuous_streamed_count : streamed_count;
    if (streamed_count > 0) {
        constexpr uint32_t kChunk = StreamedCursor::kChunkSize;
        const uint32_t disc_count = streamed_count - cont_end;
        const uint32_t cont_chunks = (cont_end + kChunk - 1u) / kChunk;
        const uint32_t disc_chunks = (disc_count + kChunk - 1u) / kChunk;
        const uint32_t total_chunks = cont_chunks + disc_chunks;
        const size_t coeff_floats = size_t(cont_end) * 5u + size_t(disc_count);
        StreamedCursor& cur = cursor ? *cursor : seg_cursor;
        if (cur.clip != this || cur.subset != nullptr || cur.cont_count != cont_end ||
            cur.disc_count != disc_count || cur.chunks.size() != total_chunks ||
            cur.offsets.size() != streamed_count || cur.coeffs.size() != coeff_floats) {
            if (cur.offsets.size() != streamed_count) cur.offsets.assign(streamed_count, 0);
            cur.coeffs.resize(coeff_floats);
            cur.chunks.assign(total_chunks, StreamedCursor::ChunkRange{1.0f, -1.0f});
            cur.clip = this;
            cur.subset = nullptr;
            cur.cont_count = cont_end;
            cur.disc_count = disc_count;
        }
        uint16_t* cursors = cur.offsets.data();
        StreamedCursor::ChunkRange* chunks = cur.chunks.data();
        float* coeffs = cur.coeffs.data();
        const bool finite_t = std::isfinite(t);
        const bool branchless = streamed_branchless;

        for (uint32_t ci = 0; ci < cont_chunks; ++ci) {
            const uint32_t begin = ci * kChunk;
            const uint32_t end = begin + kChunk < cont_end ? begin + kChunk : cont_end;
            const uint32_t len = end - begin;
            float* st = coeffs + size_t(begin) * 5u;
            float* sa = st + len;
            float* sb_c = sa + len;
            float* sc = sb_c + len;
            float* sd = sc + len;
            StreamedCursor::ChunkRange& ch = chunks[ci];
            if (finite_t && t >= ch.valid_lo && t < ch.valid_hi) {
                eval_horner_soa(t, st, sa, sb_c, sc, sd, out + begin, len);
                continue;
            }
            float valid_lo = -std::numeric_limits<float>::infinity();
            float valid_hi = std::numeric_limits<float>::infinity();
            bool cacheable = finite_t;
            for (uint32_t j = 0; j < len; ++j) {
                const uint32_t i = begin + j;
                const uint32_t b = sb[i], e = sb[i + 1];
                if (b == e) {
                    cacheable = false;
                    out[i] = 0.0f;
                    continue;
                }
                const uint32_t lo = find_streamed_segment(seg_data, b, e, t, &cursors[i]);
                if (lo > b && seg_data[lo].time > valid_lo) valid_lo = seg_data[lo].time;
                if (lo + 1 < e && seg_data[lo + 1].time < valid_hi) valid_hi = seg_data[lo + 1].time;
                const Segment& s = seg_data[lo];
                if ((!branchless && (!(s.time > -1e30f) || s.time > 1e30f)) ||
                    (!finite_t && s.a == 0.0f && s.b == 0.0f && s.c == 0.0f)) {
                    st[j] = 0.0f;
                    sa[j] = 0.0f;
                    sb_c[j] = 0.0f;
                    sc[j] = 0.0f;
                    sd[j] = s.d;
                    out[i] = s.d;
                } else {
                    st[j] = s.time;
                    sa[j] = s.a;
                    sb_c[j] = s.b;
                    sc[j] = s.c;
                    sd[j] = s.d;
                    const float dt = t - s.time;
                    out[i] = ((s.a * dt + s.b) * dt + s.c) * dt + s.d;
                }
            }
            if (cacheable && t >= valid_lo && t < valid_hi) {
                ch.valid_lo = valid_lo;
                ch.valid_hi = valid_hi;
            } else {
                ch.valid_lo = 1.0f;
                ch.valid_hi = -1.0f;
            }
        }

        if (disc_count > 0) {
            float* dd = coeffs + size_t(cont_end) * 5u;
            for (uint32_t ci = 0; ci < disc_chunks; ++ci) {
                const uint32_t d_begin = ci * kChunk;
                const uint32_t d_end = d_begin + kChunk < disc_count ? d_begin + kChunk : disc_count;
                StreamedCursor::ChunkRange& ch = chunks[cont_chunks + ci];
                if (finite_t && t >= ch.valid_lo && t < ch.valid_hi) {
                    std::memcpy(out + cont_end + d_begin, dd + d_begin, size_t(d_end - d_begin) * sizeof(float));
                    continue;
                }
                float valid_lo = -std::numeric_limits<float>::infinity();
                float valid_hi = std::numeric_limits<float>::infinity();
                bool cacheable = finite_t;
                for (uint32_t d_i = d_begin; d_i < d_end; ++d_i) {
                    const uint32_t i = cont_end + d_i;
                    const uint32_t b = sb[i], e = sb[i + 1];
                    if (b == e) {
                        cacheable = false;
                        out[i] = 0.0f;
                        continue;
                    }
                    const uint32_t lo = find_streamed_segment(seg_data, b, e, t, &cursors[i]);
                    if (lo > b && seg_data[lo].time > valid_lo) valid_lo = seg_data[lo].time;
                    if (lo + 1 < e && seg_data[lo + 1].time < valid_hi) valid_hi = seg_data[lo + 1].time;
                    const float val = seg_data[lo].d;
                    dd[d_i] = val;
                    out[i] = val;
                }
                if (cacheable && t >= valid_lo && t < valid_hi) {
                    ch.valid_lo = valid_lo;
                    ch.valid_hi = valid_hi;
                } else {
                    ch.valid_lo = 1.0f;
                    ch.valid_hi = -1.0f;
                }
            }
        }
    }
    // 2. Dense curves: compute frame indices and blend weight once for all curves.
    float* out_d = out + streamed_count;
    if (dense_count > 0) {
        if (dense_frames <= 0) {
            std::memset(out_d, 0, size_t(dense_count) * sizeof(float));
        } else {
            float f = (t - dense_begin) * dense_rate;
            if (!(f > 0.0f)) f = 0.0f;
            const float last = float(dense_frames - 1);
            if (f > last) f = last;
            const int32_t i0 = int32_t(f);
            const int32_t i1 = i0 + 1 < dense_frames ? i0 + 1 : i0;
            const float w = f - float(i0);
            const float* row0 = dense.data() + size_t(i0) * dense_count;
            if (i0 == i1 || w == 0.0f) {
                std::memcpy(out_d, row0, size_t(dense_count) * sizeof(float));
            } else {
                const float* row1 = dense.data() + size_t(i1) * dense_count;
                uint32_t i = 0;
#if defined(__ARM_NEON)
                const float32x4_t vw = vdupq_n_f32(w);
                for (; i + 4 <= dense_count; i += 4) {
                    const float32x4_t v0 = vld1q_f32(row0 + i);
                    const float32x4_t v1 = vld1q_f32(row1 + i);
                    vst1q_f32(out_d + i, vmlaq_f32(v0, vsubq_f32(v1, v0), vw));
                }
#endif
                for (; i < dense_count; i++) out_d[i] = row0[i] + (row1[i] - row0[i]) * w;
            }
        }
    }
    // Copy at most 3 leading constant floats so any multi-channel binding starting < const_base
    // and straddling const_base reads valid channels directly from `out`.
    const size_t tail = constants.size() < 3u ? constants.size() : 3u;
    if (tail) std::memcpy(out_d + dense_count, constants.data(), tail * sizeof(float));
}

void ClipData::sample(float t, float* out, StreamedCursor* cursor) const {
    sample_dynamic(t, out, cursor);
    if (constants.size() > 3u) {
        std::memcpy(out + streamed_count + dense_count + 3u, constants.data() + 3u,
                    (constants.size() - 3u) * sizeof(float));
    }
}

void ClipData::build_curve_subset(const std::vector<uint32_t>& binding_indices, CurveSubset& out) const {
    out.streamed_cont.clear();
    out.streamed_disc.clear();
    out.dense_idx.clear();
    out.const_idx.clear();
    const uint32_t cont_end = continuous_streamed_count < streamed_count ? continuous_streamed_count : streamed_count;
    const uint32_t dense_end = streamed_count + dense_count;
    const uint32_t total = dense_end + uint32_t(constants.size());
    std::vector<uint32_t> curves;
    curves.reserve(binding_indices.size() * 4);
    for (uint32_t bi : binding_indices) {
        if (bi >= bindings.size()) continue;
        const Binding& b = bindings[bi];
        const uint32_t n = std::min<uint32_t>(uint32_t(b.curves), 4u);
        for (uint32_t k = 0; k < n; ++k) {
            const uint32_t ci = b.first_curve + k;
            if (ci < total) curves.push_back(ci);
        }
    }
    std::sort(curves.begin(), curves.end());
    curves.erase(std::unique(curves.begin(), curves.end()), curves.end());
    for (uint32_t ci : curves) {
        if (ci < cont_end) out.streamed_cont.push_back(ci);
        else if (ci < streamed_count) out.streamed_disc.push_back(ci);
        else if (ci < dense_end) out.dense_idx.push_back(ci - streamed_count);
        else out.const_idx.push_back(ci - dense_end);
    }
}

void ClipData::sample_subset_dynamic(float t, float* out, const CurveSubset& subset,
                                     StreamedCursor* cursor) const {
    if (!subset.streamed_cont.empty() || !subset.streamed_disc.empty()) {
        constexpr uint32_t kChunk = StreamedCursor::kChunkSize;
        const Segment* seg_data = segs.data();
        const uint32_t* sb = seg_begin.data();
        const uint32_t n_cont = uint32_t(subset.streamed_cont.size());
        const uint32_t n_disc = uint32_t(subset.streamed_disc.size());
        const uint32_t cont_chunks = (n_cont + kChunk - 1u) / kChunk;
        const uint32_t disc_chunks = (n_disc + kChunk - 1u) / kChunk;
        const uint32_t total_chunks = cont_chunks + disc_chunks;
        const size_t coeff_floats = size_t(n_cont) * 5u + size_t(n_disc);
        StreamedCursor& cur = cursor ? *cursor : seg_cursor;
        if (cur.clip != this || cur.subset != &subset || cur.cont_count != n_cont ||
            cur.disc_count != n_disc || cur.chunks.size() != total_chunks ||
            cur.offsets.size() != streamed_count || cur.coeffs.size() != coeff_floats) {
            if (cur.offsets.size() != streamed_count) cur.offsets.assign(streamed_count, 0);
            cur.coeffs.resize(coeff_floats);
            cur.chunks.assign(total_chunks, StreamedCursor::ChunkRange{1.0f, -1.0f});
            cur.clip = this;
            cur.subset = &subset;
            cur.cont_count = n_cont;
            cur.disc_count = n_disc;
        }
        uint16_t* cursors = cur.offsets.data();
        StreamedCursor::ChunkRange* chunks = cur.chunks.data();
        float* coeffs = cur.coeffs.data();
        const bool finite_t = std::isfinite(t);
        const bool branchless = streamed_branchless;
        const uint32_t* cont_ids = subset.streamed_cont.data();

        for (uint32_t ci = 0; ci < cont_chunks; ++ci) {
            const uint32_t begin = ci * kChunk;
            const uint32_t end = begin + kChunk < n_cont ? begin + kChunk : n_cont;
            const uint32_t len = end - begin;
            float* st = coeffs + size_t(begin) * 5u;
            float* sa = st + len;
            float* sb_c = sa + len;
            float* sc = sb_c + len;
            float* sd = sc + len;
            StreamedCursor::ChunkRange& ch = chunks[ci];
            if (finite_t && t >= ch.valid_lo && t < ch.valid_hi) {
                eval_horner_soa_indexed(t, st, sa, sb_c, sc, sd, cont_ids + begin, out, len);
                continue;
            }
            float valid_lo = -std::numeric_limits<float>::infinity();
            float valid_hi = std::numeric_limits<float>::infinity();
            bool cacheable = finite_t;
            for (uint32_t j = 0; j < len; ++j) {
                const uint32_t i = cont_ids[begin + j];
                const uint32_t b = sb[i], e = sb[i + 1];
                if (b == e) {
                    cacheable = false;
                    out[i] = 0.0f;
                    continue;
                }
                const uint32_t lo = find_streamed_segment(seg_data, b, e, t, &cursors[i]);
                if (lo > b && seg_data[lo].time > valid_lo) valid_lo = seg_data[lo].time;
                if (lo + 1 < e && seg_data[lo + 1].time < valid_hi) valid_hi = seg_data[lo + 1].time;
                const Segment& s = seg_data[lo];
                if ((!branchless && (!(s.time > -1e30f) || s.time > 1e30f)) ||
                    (!finite_t && s.a == 0.0f && s.b == 0.0f && s.c == 0.0f)) {
                    st[j] = 0.0f;
                    sa[j] = 0.0f;
                    sb_c[j] = 0.0f;
                    sc[j] = 0.0f;
                    sd[j] = s.d;
                    out[i] = s.d;
                } else {
                    st[j] = s.time;
                    sa[j] = s.a;
                    sb_c[j] = s.b;
                    sc[j] = s.c;
                    sd[j] = s.d;
                    const float dt = t - s.time;
                    out[i] = ((s.a * dt + s.b) * dt + s.c) * dt + s.d;
                }
            }
            if (cacheable && t >= valid_lo && t < valid_hi) {
                ch.valid_lo = valid_lo;
                ch.valid_hi = valid_hi;
            } else {
                ch.valid_lo = 1.0f;
                ch.valid_hi = -1.0f;
            }
        }

        if (n_disc > 0) {
            const uint32_t* disc_ids = subset.streamed_disc.data();
            float* dd = coeffs + size_t(n_cont) * 5u;
            for (uint32_t ci = 0; ci < disc_chunks; ++ci) {
                const uint32_t begin = ci * kChunk;
                const uint32_t end = begin + kChunk < n_disc ? begin + kChunk : n_disc;
                StreamedCursor::ChunkRange& ch = chunks[cont_chunks + ci];
                if (finite_t && t >= ch.valid_lo && t < ch.valid_hi) {
                    for (uint32_t k = begin; k < end; ++k) out[disc_ids[k]] = dd[k];
                    continue;
                }
                float valid_lo = -std::numeric_limits<float>::infinity();
                float valid_hi = std::numeric_limits<float>::infinity();
                bool cacheable = finite_t;
                for (uint32_t k = begin; k < end; ++k) {
                    const uint32_t i = disc_ids[k];
                    const uint32_t b = sb[i], e = sb[i + 1];
                    if (b == e) {
                        cacheable = false;
                        out[i] = 0.0f;
                        continue;
                    }
                    const uint32_t lo = find_streamed_segment(seg_data, b, e, t, &cursors[i]);
                    if (lo > b && seg_data[lo].time > valid_lo) valid_lo = seg_data[lo].time;
                    if (lo + 1 < e && seg_data[lo + 1].time < valid_hi) valid_hi = seg_data[lo + 1].time;
                    const float val = seg_data[lo].d;
                    dd[k] = val;
                    out[i] = val;
                }
                if (cacheable && t >= valid_lo && t < valid_hi) {
                    ch.valid_lo = valid_lo;
                    ch.valid_hi = valid_hi;
                } else {
                    ch.valid_lo = 1.0f;
                    ch.valid_hi = -1.0f;
                }
            }
        }
    }
    if (!subset.dense_idx.empty()) {
        float* out_d = out + streamed_count;
        const bool dense_mostly_full = subset.dense_idx.size() * 4 >= size_t(dense_count) * 3;
        if (dense_frames <= 0) {
            if (dense_mostly_full) {
                std::memset(out_d, 0, size_t(dense_count) * sizeof(float));
            } else {
                for (uint32_t i : subset.dense_idx) out_d[i] = 0.0f;
            }
        } else {
            float f = (t - dense_begin) * dense_rate;
            if (!(f > 0.0f)) f = 0.0f;
            const float last = float(dense_frames - 1);
            if (f > last) f = last;
            const int32_t i0 = int32_t(f);
            const int32_t i1 = i0 + 1 < dense_frames ? i0 + 1 : i0;
            const float w = f - float(i0);
            const float* row0 = dense.data() + size_t(i0) * dense_count;
            if (i0 == i1 || w == 0.0f) {
                if (dense_mostly_full) {
                    std::memcpy(out_d, row0, size_t(dense_count) * sizeof(float));
                } else {
                    for (uint32_t i : subset.dense_idx) out_d[i] = row0[i];
                }
            } else {
                const float* row1 = dense.data() + size_t(i1) * dense_count;
                if (dense_mostly_full) {
                    uint32_t i = 0;
#if defined(__ARM_NEON)
                    const float32x4_t vw = vdupq_n_f32(w);
                    for (; i + 4 <= dense_count; i += 4) {
                        const float32x4_t v0 = vld1q_f32(row0 + i);
                        const float32x4_t v1 = vld1q_f32(row1 + i);
                        vst1q_f32(out_d + i, vmlaq_f32(v0, vsubq_f32(v1, v0), vw));
                    }
#endif
                    for (; i < dense_count; i++) out_d[i] = row0[i] + (row1[i] - row0[i]) * w;
                } else {
                    for (uint32_t i : subset.dense_idx) out_d[i] = row0[i] + (row1[i] - row0[i]) * w;
                }
            }
        }
    }
    const size_t tail = constants.size() < 3u ? constants.size() : 3u;
    if (tail) std::memcpy(out + streamed_count + dense_count, constants.data(), tail * sizeof(float));
}

void ClipData::sample_subset(float t, float* out, const CurveSubset& subset, StreamedCursor* cursor) const {
    sample_subset_dynamic(t, out, subset, cursor);
    if (!subset.const_idx.empty()) {
        float* out_c = out + streamed_count + dense_count;
        const float* cdata = constants.data();
        if (subset.const_idx.size() * 4 >= constants.size() * 3) {
            std::memcpy(out_c, cdata, constants.size() * sizeof(float));
        } else {
            for (uint32_t i : subset.const_idx) out_c[i] = cdata[i];
        }
    }
}

}  // namespace radical::anim

namespace radical {

void AnimationClip::sync_param_curve_hashes_from_data() {
    param_curve_hashes.clear();
    if (data) {
        for (const anim::Binding& b : data->bindings) {
            if (b.type_id == int32_t(ClassID::Animator) && b.path == 0 && b.custom_type == 0 && !b.is_pptr && !b.is_int)
                param_curve_hashes.push_back(b.attribute);
        }
        if (param_curve_hashes.size() > 1) {
            std::sort(param_curve_hashes.begin(), param_curve_hashes.end());
            param_curve_hashes.erase(std::unique(param_curve_hashes.begin(), param_curve_hashes.end()),
                                     param_curve_hashes.end());
        }
    }
    param_curve_hashes_loaded = true;
}

const std::shared_ptr<const anim::ClipData>& AnimationClip::load_bindings_slow() const {
    std::lock_guard<platform::Mutex> lock(anim::g_clip_load_mutex);
    if (!source || destroyed || destroying || bindings_loaded_.load(std::memory_order_acquire)) return data;
    bool curves_ready = true;
    auto d = anim::decode_clip_bindings_from_source(source, name.c_str(), curves_ready);
    if (d) data = std::move(d);
    if (!param_curve_hashes.empty() && (!data || data->bindings.empty())) {
        param_curve_hashes.clear();
        data_version = anim::bump_clip_data_mutation_epoch();
    }
    if (curves_ready) curves_loaded_.store(true, std::memory_order_release);
    bindings_loaded_.store(true, std::memory_order_release);
    return data;
}

const std::shared_ptr<const anim::ClipData>& AnimationClip::load_curves_slow() const {
    std::lock_guard<platform::Mutex> lock(anim::g_clip_load_mutex);
    if (!source || destroyed || destroying || curves_loaded_.load(std::memory_order_acquire)) return data;
    if (!bindings_loaded_.load(std::memory_order_acquire)) {
        auto d = anim::decode_clip_full_from_source(source, name.c_str());
        if (d) data = std::move(d);
        if (!param_curve_hashes.empty() && (!data || data->bindings.empty())) {
            param_curve_hashes.clear();
            data_version = anim::bump_clip_data_mutation_epoch();
        }
        bindings_loaded_.store(true, std::memory_order_release);
        curves_loaded_.store(true, std::memory_order_release);
        return data;
    }
    if (data && !data->bindings.empty() && !data->curves_loaded.load(std::memory_order_acquire)) {
        anim::decode_clip_curves_into(*const_cast<anim::ClipData*>(data.get()), source, name.c_str());
        if (!param_curve_hashes.empty() && data->bindings.empty()) {
            param_curve_hashes.clear();
            data_version = anim::bump_clip_data_mutation_epoch();
        }
    }
    curves_loaded_.store(true, std::memory_order_release);
    return data;
}

}  // namespace radical
