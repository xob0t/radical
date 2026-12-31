// Serialized demand-load tests for AnimationClip (Tier 1 header -> Tier 2a bindings -> Tier 2b curves):
// 1. Tier 1 -> Tier 2a -> Tier 2b transition, loop_blend endpoints, and pre-normalized constant quaternions.
// 2. Direct Tier 1 -> Tier 2b decode matches stepped Tier 1 -> 2a -> 2b bit-for-bit.
// 3. ScopedObjectTable reloads and re-releases a scene file's object table after release_object_table().
// 4. Runtime add_event(), set_events(), and clone_clip() (full + range) on Tier-1 clips preserve curves and loop_blend.
// 5. Resources.UnloadUnusedAssets() keeps PPtr and AnimationEvent object references alive on Tier-1 clips without
//    loading curve arrays (Tier 2b), and leaves plain Tier-1 clips (no PPtrs, no events) at Tier 1.
// 6. Retiring a Tier-1 clip clears source and prevents subsequent demand loads.
// 7. Tier-1 ParameterCurvePlan: SetFloat / SetFloatDamp / parameter_controlled_by_curve never trigger Tier-2a
//    ensure_bindings() on unplayed clips, work across base controllers and depth >= 2 AnimatorOverrideController
//    chains, survive unrelated clip retirements, and preserve bound-Animator release-to-default semantics.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

#include "animation/animation.h"
#include "animation/animator_internal.h"
#include "animation/data.h"
#include "animation/humanoid.h"
#include "scripting/icalls.h"
#include "animation/objects.h"
#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "core/object.h"
#include "player/player.h"
#include "serialize/asset_db.h"
#include "serialize/pooled_fs.h"
#include "test_assert.h"
#include "test_env.h"
#include "test_runner.h"

namespace fs = std::filesystem;
using namespace radical;
using namespace radical::serialize;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

bool near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

uint32_t float_bits(float v) {
    uint32_t u = 0;
    std::memcpy(&u, &v, 4);
    return u;
}

void push_le16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(uint8_t(v));
    b.push_back(uint8_t(v >> 8));
}
void push_le32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; i++) b.push_back(uint8_t(v >> (8 * i)));
}
void push_le64(std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 0; i < 8; i++) b.push_back(uint8_t(v >> (8 * i)));
}
void push_be32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 3; i >= 0; i--) b.push_back(uint8_t(v >> (8 * i)));
}
void push_be64(std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 7; i >= 0; i--) b.push_back(uint8_t(v >> (8 * i)));
}
void push_f32(std::vector<uint8_t>& b, float v) { push_le32(b, float_bits(v)); }
void push_rtts_str(std::vector<uint8_t>& b, const std::string& s) {
    push_le32(b, uint32_t(s.size()));
    b.insert(b.end(), s.begin(), s.end());
}
void push_unity_str(std::vector<uint8_t>& b, const std::string& s) {
    push_le32(b, uint32_t(s.size()));
    b.insert(b.end(), s.begin(), s.end());
    while (b.size() % 4) b.push_back(0);
}
void align4(std::vector<uint8_t>& b) {
    while (b.size() % 4) b.push_back(0);
}

struct NodeSpec {
    uint8_t level;
    const char* type;
    const char* name;
    int32_t byte_size;
    uint32_t meta_flag;
};

std::vector<uint8_t> build_schema() {
    constexpr uint32_t kAlign = 0x4000u;

    const std::vector<NodeSpec> bs_nodes = {
        {0, "BuildSettings", "Base", -1, 0},
        {1, "vector", "scenes", -1, 0},
        {2, "Array", "Array", -1, 0},
        {3, "int", "size", 4, 0},
        {3, "string", "data", -1, 0},
        {4, "Array", "Array", -1, kAlign},
        {5, "int", "size", 4, 0},
        {5, "char", "data", 1, 0},
    };

    const std::vector<NodeSpec> text_nodes = {
        {0, "TextAsset", "Base", -1, 0},
        {1, "string", "m_Name", -1, 0},
        {2, "Array", "Array", -1, kAlign},
        {3, "int", "size", 4, 0},
        {3, "char", "data", 1, 0},
        {1, "string", "m_Script", -1, 0},
        {2, "Array", "Array", -1, kAlign},
        {3, "int", "size", 4, 0},
        {3, "char", "data", 1, 0},
    };

    const std::vector<NodeSpec> clip_nodes = {
        {0, "AnimationClip", "Base", -1, 0},
        {1, "string", "m_Name", -1, 0},
        {2, "Array", "Array", -1, kAlign},
        {3, "int", "size", 4, 0},
        {3, "char", "data", 1, 0},
        {1, "bool", "m_Legacy", 1, kAlign},
        {1, "int", "m_WrapMode", 4, 0},
        {1, "float", "m_SampleRate", 4, 0},
        {1, "ClipMuscleConstant", "m_MuscleClip", -1, 0},
        {2, "OffsetPtr", "m_Clip", -1, 0},
        {3, "Clip", "data", -1, 0},
        {4, "StreamedClip", "m_StreamedClip", -1, 0},
        {5, "vector", "data", -1, 0},
        {6, "Array", "Array", -1, 0},
        {7, "int", "size", 4, 0},
        {7, "unsigned int", "data", 4, 0},
        {5, "unsigned int", "curveCount", 4, 0},
        {5, "unsigned int", "discreteCurveCount", 4, 0},
        {4, "DenseClip", "m_DenseClip", -1, 0},
        {5, "int", "m_FrameCount", 4, 0},
        {5, "unsigned int", "m_CurveCount", 4, 0},
        {5, "float", "m_SampleRate", 4, 0},
        {5, "float", "m_BeginTime", 4, 0},
        {5, "vector", "m_SampleArray", -1, 0},
        {6, "Array", "Array", -1, 0},
        {7, "int", "size", 4, 0},
        {7, "float", "data", 4, 0},
        {4, "ConstantClip", "m_ConstantClip", -1, 0},
        {5, "vector", "data", -1, 0},
        {6, "Array", "Array", -1, 0},
        {7, "int", "size", 4, 0},
        {7, "float", "data", 4, 0},
        {2, "float", "m_StartTime", 4, 0},
        {2, "float", "m_StopTime", 4, 0},
        {2, "bool", "m_LoopTime", 1, 0},
        {2, "bool", "m_LoopBlend", 1, 0},
        {2, "bool", "m_LoopBlendPositionXZ", 1, 0},
        {2, "bool", "m_LoopBlendOrientation", 1, kAlign},
        {2, "vector", "m_ValueArrayDelta", -1, 0},
        {3, "Array", "Array", -1, 0},
        {4, "int", "size", 4, 0},
        {4, "ValueDelta", "data", 8, 0},
        {5, "float", "m_Start", 4, 0},
        {5, "float", "m_Stop", 4, 0},
        {1, "AnimationClipBindingConstant", "m_ClipBindingConstant", -1, 0},
        {2, "vector", "genericBindings", -1, 0},
        {3, "Array", "Array", -1, 0},
        {4, "int", "size", 4, 0},
        {4, "GenericBinding", "data", 28, 0},
        {5, "unsigned int", "path", 4, 0},
        {5, "unsigned int", "attribute", 4, 0},
        {5, "PPtr<Object>", "script", 12, 0},
        {6, "int", "m_FileID", 4, 0},
        {6, "SInt64", "m_PathID", 8, 0},
        {5, "int", "typeID", 4, 0},
        {5, "UInt8", "customType", 1, 0},
        {5, "UInt8", "isPPtrCurve", 1, 0},
        {5, "UInt8", "isIntCurve", 1, kAlign},
        {2, "vector", "pptrCurveMapping", -1, 0},
        {3, "Array", "Array", -1, 0},
        {4, "int", "size", 4, 0},
        {4, "PPtr<Object>", "data", 12, 0},
        {5, "int", "m_FileID", 4, 0},
        {5, "SInt64", "m_PathID", 8, 0},
        {1, "vector", "m_Events", -1, 0},
        {2, "Array", "Array", -1, 0},
        {3, "int", "size", 4, 0},
        {3, "AnimationEvent", "data", -1, 0},
        {4, "float", "time", 4, 0},
        {4, "string", "functionName", -1, 0},
        {5, "Array", "Array", -1, kAlign},
        {6, "int", "size", 4, 0},
        {6, "char", "data", 1, 0},
        {4, "string", "data", -1, 0},
        {5, "Array", "Array", -1, kAlign},
        {6, "int", "size", 4, 0},
        {6, "char", "data", 1, 0},
        {4, "PPtr<Object>", "objectReferenceParameter", 12, 0},
        {5, "int", "m_FileID", 4, 0},
        {5, "SInt64", "m_PathID", 8, 0},
        {4, "float", "floatParameter", 4, 0},
        {4, "int", "intParameter", 4, 0},
        {4, "int", "messageOptions", 4, 0},
    };

    std::vector<std::string> strings;
    std::unordered_map<std::string, uint32_t> str_idx;
    auto sid = [&](const std::string& s) -> uint32_t {
        auto it = str_idx.find(s);
        if (it != str_idx.end()) return it->second;
        uint32_t id = uint32_t(strings.size());
        strings.push_back(s);
        str_idx[s] = id;
        return id;
    };
    sid("");

    struct ClassDef {
        int32_t id;
        const char* name;
        const std::vector<NodeSpec>* nodes;
    };
    const ClassDef classes[] = {
        {49, "TextAsset", &text_nodes},
        {74, "AnimationClip", &clip_nodes},
        {141, "BuildSettings", &bs_nodes},
    };
    for (const auto& c : classes) {
        sid(c.name);
        for (const auto& n : *c.nodes) {
            sid(n.type);
            sid(n.name);
        }
    }

    std::vector<uint8_t> out;
    out.insert(out.end(), {'R', 'T', 'T', 'S'});
    push_le32(out, 1);
    push_rtts_str(out, "6000.3.23f1");
    push_rtts_str(out, "synthetic clip_demand_load schema");
    push_le32(out, uint32_t(strings.size()));
    for (const std::string& s : strings) push_rtts_str(out, s);
    push_le32(out, 0);
    push_le32(out, uint32_t(sizeof(classes) / sizeof(classes[0])));
    for (const auto& c : classes) {
        push_le32(out, uint32_t(c.id));
        push_le32(out, sid(c.name));
        push_le32(out, sid(""));
        push_le32(out, 0);
        push_le64(out, 0);
        push_le32(out, uint32_t(c.nodes->size()));
        for (const auto& n : *c.nodes) {
            out.push_back(n.level);
            out.push_back(0);
            push_le16(out, 1);
            push_le32(out, sid(n.type));
            push_le32(out, sid(n.name));
            push_le32(out, uint32_t(n.byte_size));
            push_le32(out, n.meta_flag);
        }
    }
    return out;
}

struct ObjSpec {
    int64_t path_id;
    int32_t class_id;
    std::vector<uint8_t> payload;
};

std::vector<uint8_t> build_serialized_file(const std::vector<ObjSpec>& objs) {
    std::vector<uint8_t> meta;
    const char* ver = "6000.3.23f1";
    meta.insert(meta.end(), ver, ver + std::strlen(ver) + 1);
    push_le32(meta, 5);
    meta.push_back(0);
    push_le32(meta, uint32_t(objs.size()));
    for (const auto& o : objs) {
        push_le32(meta, uint32_t(o.class_id));
        meta.push_back(0);
        meta.push_back(0xFF);
        meta.push_back(0xFF);
        for (int i = 0; i < 16; i++) meta.push_back(0);
    }
    push_le32(meta, uint32_t(objs.size()));
    align4(meta);

    std::vector<uint8_t> data;
    std::vector<uint64_t> offsets;
    for (const auto& o : objs) {
        while (data.size() % 8) data.push_back(0);
        offsets.push_back(data.size());
        data.insert(data.end(), o.payload.begin(), o.payload.end());
    }
    for (size_t i = 0; i < objs.size(); i++) {
        push_le64(meta, uint64_t(objs[i].path_id));
        push_le64(meta, offsets[i]);
        push_le32(meta, uint32_t(objs[i].payload.size()));
        push_le32(meta, uint32_t(i));
    }
    push_le32(meta, 0);
    push_le32(meta, 0);
    push_le32(meta, 0);
    meta.push_back(0);

    const uint64_t header_size = 48;
    const uint64_t data_offset = (header_size + meta.size() + 15) & ~uint64_t(15);
    const uint64_t file_size = data_offset + data.size();

    std::vector<uint8_t> out;
    push_be32(out, 0);
    push_be32(out, 0);
    push_be32(out, 22);
    push_be32(out, 0);
    out.push_back(0);
    out.push_back(0);
    out.push_back(0);
    out.push_back(0);
    push_be32(out, uint32_t(meta.size()));
    push_be64(out, file_size);
    push_be64(out, data_offset);
    push_be64(out, 0);
    out.insert(out.end(), meta.begin(), meta.end());
    out.resize(size_t(data_offset), 0);
    out.insert(out.end(), data.begin(), data.end());
    return out;
}

std::vector<uint8_t> make_text_payload(const std::string& name, const std::string& text) {
    std::vector<uint8_t> p;
    push_unity_str(p, name);
    push_unity_str(p, text);
    return p;
}

struct ClipSpec {
    std::string name;
    float start_time = 0.0f;
    float stop_time = 2.0f;
    bool loop_time = true;
    bool loop_blend = true;
    int64_t pptr_path_id = 0;   // if != 0, adds a PPtr curve referencing this path_id
    int64_t event_path_id = 0;  // if != 0, adds an AnimationEvent referencing this path_id
    uint32_t param_curve_hash = 0;      // if != 0, adds an Animator float parameter curve (typeID=95, path=0)
    float param_curve_const = 5.0f;     // constant value for the Animator float parameter curve
    uint32_t non_param_anim_hash = 0;   // if != 0, adds non-matching Animator curves (non-zero path, is_int=1)
    bool unbaked = false;
};

// Builds a non-legacy AnimationClip payload with:
//   curve 0 (streamed): scalar float linear 0 -> 10 over [0, 2]
//   curve 1 (dense):    scalar float sampled at 2 Hz over 5 frames: [1, 2, 3, 4, 5]
//   curves 2..5 (const): Transform localRotation quaternion (0, 0, 0, 2) -> prenormalizes to (0, 0, 0, 1)
//   optional curve 6 (const): PPtr curve mapped to pptr_path_id
std::vector<uint8_t> make_clip_payload(const ClipSpec& spec) {
    std::vector<uint8_t> p;
    push_unity_str(p, spec.name);
    p.push_back(0);  // m_Legacy = false
    align4(p);
    push_le32(p, 0);       // m_WrapMode
    push_f32(p, 30.0f);    // m_SampleRate

    // m_MuscleClip.m_Clip.data.m_StreamedClip
    // 1 continuous curve: frame at -FLT_MAX (0.0), frame at 0.0 (slope c=5, d=0 -> 5*t), frame at +inf (0 keys)
    std::vector<uint32_t> streamed;
    streamed.push_back(float_bits(-std::numeric_limits<float>::max()));
    streamed.push_back(1u);
    streamed.push_back(0u);
    streamed.push_back(float_bits(0.0f));
    streamed.push_back(float_bits(0.0f));
    streamed.push_back(float_bits(0.0f));
    streamed.push_back(float_bits(0.0f));

    streamed.push_back(float_bits(0.0f));
    streamed.push_back(1u);
    streamed.push_back(0u);
    streamed.push_back(float_bits(0.0f));
    streamed.push_back(float_bits(0.0f));
    streamed.push_back(float_bits(5.0f));
    streamed.push_back(float_bits(0.0f));

    streamed.push_back(float_bits(std::numeric_limits<float>::infinity()));
    streamed.push_back(0u);

    push_le32(p, uint32_t(streamed.size()));
    for (uint32_t w : streamed) push_le32(p, w);
    push_le32(p, 1u);  // curveCount
    push_le32(p, 0u);  // discreteCurveCount

    // m_DenseClip: 5 frames, 1 curve, 2 Hz, begin = 0.0 -> values 1, 2, 3, 4, 5
    const float dense_vals[5] = {1.0f, 2.0f, 3.0f, 4.0f, 5.0f};
    push_le32(p, 5u);
    push_le32(p, 1u);
    push_f32(p, 2.0f);
    push_f32(p, 0.0f);
    push_le32(p, 5u);
    for (float v : dense_vals) push_f32(p, v);

    // m_ConstantClip: unnormalized quaternion (0, 3, 0, 4) [norm = 5 -> (0, 0.6, 0, 0.8)]
    // plus optional 0.0f index for PPtr curve and optional Animator parameter curves.
    std::vector<float> consts = {0.0f, 3.0f, 0.0f, 4.0f};
    if (spec.pptr_path_id != 0) consts.push_back(0.0f);
    if (spec.param_curve_hash != 0) consts.push_back(spec.param_curve_const);
    if (spec.non_param_anim_hash != 0) {
        consts.push_back(1.0f);
        consts.push_back(2.0f);
    }
    push_le32(p, uint32_t(consts.size()));
    for (float v : consts) push_f32(p, v);

    // m_StartTime, m_StopTime, m_LoopTime, m_LoopBlend
    push_f32(p, spec.start_time);
    push_f32(p, spec.stop_time);
    p.push_back(spec.loop_time ? 1 : 0);
    p.push_back(spec.loop_blend ? 1 : 0);
    p.push_back(!spec.unbaked);
    p.push_back(!spec.unbaked);
    align4(p);

    // m_ValueArrayDelta: one endpoint per curve. Give curve 0 a non-zero delta (start=0, stop=10 -> delta=-10).
    const uint32_t total_curves = 1u + 1u + uint32_t(consts.size());
    push_le32(p, total_curves);
    for (uint32_t i = 0; i < total_curves; i++) {
        push_f32(p, i == 0 ? 0.0f : 0.0f);
        push_f32(p, i == 0 ? 10.0f : 0.0f);
    }

    // m_ClipBindingConstant.genericBindings
    struct RawBind {
        uint32_t path, attr;
        int32_t type_id;
        uint8_t custom, is_pptr, is_int;
    };
    std::vector<RawBind> binds = {
        {0u, anim::crc32("StreamedProp"), 114, 0, 0, 0},
        {0u, anim::crc32("DenseProp"), 114, 0, 0, 0},
        {0u, anim::kTransformRotation, 4, anim::kCustomTransform, 0, 0},
    };
    if (spec.unbaked) {
        binds[0] = {0, 7, int32_t(ClassID::Animator), anim::kCustomAnimatorMuscle, 0, 0};
        binds[1] = {0, 11, int32_t(ClassID::Animator), anim::kCustomAnimatorMuscle, 0, 0};
    }
    if (spec.pptr_path_id != 0) binds.push_back({0u, 0u, 212, anim::kCustomSpriteRenderer, 1, 0});
    if (spec.param_curve_hash != 0)
        binds.push_back({0u, spec.param_curve_hash, int32_t(ClassID::Animator), 0, 0, 0});
    if (spec.non_param_anim_hash != 0) {
        // Non-zero path and isIntCurve=1 must NOT be classified as Animator float parameter curves.
        binds.push_back({anim::crc32("Child"), spec.non_param_anim_hash, int32_t(ClassID::Animator), 0, 0, 0});
        binds.push_back({0u, spec.non_param_anim_hash, int32_t(ClassID::Animator), 0, 0, 1});
    }
    push_le32(p, uint32_t(binds.size()));
    for (const auto& b : binds) {
        push_le32(p, b.path);
        push_le32(p, b.attr);
        push_le32(p, 0u);  // script file_id
        push_le64(p, 0u);  // script path_id
        push_le32(p, uint32_t(b.type_id));
        p.push_back(b.custom);
        p.push_back(b.is_pptr);
        p.push_back(b.is_int);
        align4(p);
    }

    // m_ClipBindingConstant.pptrCurveMapping
    if (spec.pptr_path_id != 0) {
        push_le32(p, 1u);
        push_le32(p, 0u);
        push_le64(p, uint64_t(spec.pptr_path_id));
    } else {
        push_le32(p, 0u);
    }

    // m_Events
    if (spec.event_path_id != 0) {
        push_le32(p, 1u);
        push_f32(p, 0.75f);
        push_unity_str(p, "OnClipBeat");
        push_unity_str(p, "beat");
        push_le32(p, 0u);
        push_le64(p, uint64_t(spec.event_path_id));
        push_f32(p, 1.5f);
        push_le32(p, 7u);
        push_le32(p, 1u);
    } else {
        push_le32(p, 0u);
    }

    return p;
}

void write_bytes(const fs::path& p, const std::vector<uint8_t>& bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
}

}  // namespace

RADICAL_TEST_MAIN() {
    test::set_env("RADICAL_ANIM_PRELOAD_CURVES", "0");
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const fs::path root = fs::temp_directory_path() / "radical_clip_demand_load_test";
    std::error_code ec;
    fs::remove_all(root, ec);

    const fs::path data_dir = root / "data";
    const fs::path schema_dir = root / "schemas";
    write_bytes(schema_dir / "6000.3.23f1.bin", build_schema());

    // BuildSettings (required by AssetDatabase::open)
    std::vector<uint8_t> bs_payload;
    push_le32(bs_payload, 1u);
    push_unity_str(bs_payload, "Assets/Test.unity");
    write_bytes(data_dir / "globalgamemanagers", build_serialized_file({{1, 141, bs_payload}}));

    // Clips and TextAssets inside level0:
    //   10: TextAsset (PPtr target)
    //   11: TextAsset (AnimationEvent target)
    //   12: TextAsset (unreferenced target)
    //   20: ClipStepped   (Tier 1 -> 2a -> 2b, loop_blend=true, PPtr + Event)
    //   21: ClipDirect    (Tier 1 -> 2b directly, loop_blend=true, PPtr + Event)
    //   22: ClipReleased  (Tier 1 -> release_object_table -> 2a -> 2b)
    //   23: ClipMutate    (Tier 1 -> add_event / set_events)
    //   24: ClipClone     (Tier 1 -> clone_clip full + range)
    //   25: ClipReach     (Tier 1 -> UnloadUnusedAssets reachability for PPtr + Event)
    //   26: ClipPlain     (Tier 1 -> UnloadUnusedAssets stays Tier 1 when no PPtrs/events)
    //   27: ClipRetire    (Tier 1 -> retire clears source)
    ClipSpec unbaked{"Unbaked"};
    unbaked.unbaked = true;
    const std::vector<ObjSpec> level0_objs = {
        {33, 74, make_clip_payload(unbaked)},
        {10, 49, make_text_payload("PPtrTarget", "pptr")},
        {11, 49, make_text_payload("EventTarget", "event")},
        {12, 49, make_text_payload("UnusedTarget", "unused")},
        {20, 74, make_clip_payload({"ClipStepped", 0.0f, 2.0f, true, true, 10, 11})},
        {21, 74, make_clip_payload({"ClipDirect", 0.0f, 2.0f, true, true, 10, 11})},
        {22, 74, make_clip_payload({"ClipReleased", 0.0f, 2.0f, true, true, 10, 11})},
        {23, 74, make_clip_payload({"ClipMutate", 0.0f, 2.0f, true, true, 0, 0})},
        {24, 74, make_clip_payload({"ClipClone", 0.0f, 2.0f, true, true, 10, 11})},
        {25, 74, make_clip_payload({"ClipReach", 0.0f, 2.0f, true, false, 10, 11})},
        {26, 74, make_clip_payload({"ClipPlain", 0.0f, 2.0f, false, false, 0, 0})},
        {27, 74, make_clip_payload({"ClipRetire", 0.0f, 2.0f, false, false, 0, 0})},
        {28, 74,
         make_clip_payload({"ClipParamDriven", 0.0f, 2.0f, false, false, 0, 0, anim::crc32("CurveParam"), 5.0f,
                            anim::crc32("NotCurveParam")})},
        {29, 74, make_clip_payload({"ClipParamPlainA", 0.0f, 2.0f, false, false, 0, 0})},
        {30, 74, make_clip_payload({"ClipParamPlainB", 0.0f, 2.0f, false, false, 0, 0})},
        {31, 74, make_clip_payload({"ClipUnrelated", 0.0f, 2.0f, false, false, 0, 0})},
        {32, 74, make_clip_payload({"ClipPreloaded", 0.0f, 2.0f, true, true, 10, 11})},
        {34, 74, make_clip_payload({"ClipFallbackTable", 0.0f, 2.0f, true, true, 10, 11})},
        // Genuine ObjectInfo::kOverflowSize (> 1,048,575 bytes) AnimationClip to verify overflow-row
        // byte_size preservation in DeferredSourceInfo with 0 object-table reloads.
        {35, 74, [&]() {
             std::vector<uint8_t> p = make_clip_payload({"ClipOverflow", 0.0f, 2.0f, true, true, 10, 11});
             // Pad trailing bytes beyond ObjectInfo::kOverflowSize (1,048,575 bytes); AnimationClip
             // reader stops after m_Events so trailing bytes exercise SerializedFile overflow rows cleanly.
             p.resize(size_t(ObjectInfo::kOverflowSize) + 4096, 0);
             return p;
         }()},
        {36, 74, make_clip_payload({"ClipReplacedSource", 0.0f, 3.0f, false, false, 0, 0})},
    };
    write_bytes(data_dir / "level0", build_serialized_file(level0_objs));

    expect(assets::open(data_dir.string(), schema_dir.string()), "open synthetic AssetDatabase");
    SerializedFile* level0 = assets::db().file("level0");
    expect(level0 != nullptr, "level0 file opened");
    if (!level0) return 1;

    auto load_clip = [&](int64_t path_id) -> AnimationClip* {
        Object* o = assets::load(assets::db().find(level0, path_id));
        return o && o->class_id == ClassID::AnimationClip ? static_cast<AnimationClip*>(o) : nullptr;
    };

    {
        auto* clip = load_clip(33);
        auto root_curves = reinterpret_cast<bool (*)(intptr_t)>(
            icalls::registered_for_test("UnityEngine.AnimationClip::get_hasRootCurves_Injected(System.IntPtr)"));
        auto human_motion = reinterpret_cast<bool (*)(intptr_t)>(
            icalls::registered_for_test("UnityEngine.AnimationClip::get_humanMotion_Injected(System.IntPtr)"));
        expect(root_curves && human_motion && root_curves(intptr_t(clip)) && human_motion(intptr_t(clip)) &&
                   !clip->curves_loaded(), "unbaked RootT/Q retain clip metadata before curve loading");
        const auto& d = clip->ensure_curves();
        expect(d && d->motion_curves[0] == 0 && d->motion_curves[4] == 1 &&
                   root_curves(intptr_t(clip)) && human_motion(intptr_t(clip)),
               "unbaked RootT/Q still report root and human motion after extraction");
        clip->add_event({});
        expect(root_curves(intptr_t(clip)) && human_motion(intptr_t(clip)),
               "editing events keeps unbaked root metadata");
    }

    // 1. Tier 1 -> Tier 2a -> Tier 2b
    {
        AnimationClip* c = load_clip(20);
        expect(c != nullptr, "1: ClipStepped loaded");
        if (!c) return 1;
        expect(c->name == "ClipStepped" && near(c->length, 2.0f) && near(c->start_time, 0.0f) &&
                   near(c->stop_time, 2.0f) && c->loop_time && c->has_pptr_curves && c->has_events,
               "1: Tier 1 header metadata populated without decoding ClipData");
        expect(!c->data && bool(c->source), "1: Tier 1 leaves data null and records source");

        const auto& d2a = c->ensure_bindings();
        expect(d2a != nullptr && d2a->bindings.size() == 4 && d2a->events.size() == 1 && d2a->pptrs.size() == 1 &&
                   d2a->loop_blend,
               "1: Tier 2a decodes bindings, events, pptrs, and loop_blend");
        expect(!d2a->curves_loaded.load(std::memory_order_acquire) && d2a->segs.empty() && d2a->dense.empty() &&
                   d2a->constants.empty(),
               "1: Tier 2a leaves streamed/dense/constant curve arrays unloaded");

        const auto& d2b = c->ensure_curves();
        expect(d2b.get() == d2a.get() && d2b->curves_loaded.load(std::memory_order_acquire),
               "1: Tier 2b populates curves in-place on existing ClipData");
        expect(!d2b->segs.empty() && d2b->dense.size() == 5 && d2b->constants.size() == 5,
               "1: Tier 2b populates streamed, dense, and constant arrays");
        expect(!d2b->loop_deltas.empty() && near(d2b->loop_deltas[0].x, -10.0f),
               "1: Tier 2b computes loop_blend deltas from m_ValueArrayDelta");
        // Constant quaternion (0, 3, 0, 4) must be prenormalized to (0, 0.6, 0, 0.8).
        expect(near(d2b->constants[0], 0.0f) && near(d2b->constants[1], 0.6f) && near(d2b->constants[2], 0.0f) &&
                   near(d2b->constants[3], 0.8f),
               "1: Tier 2b prenormalizes constant rotation quaternions");

        std::vector<float> out(d2b->curve_count(), 0.0f);
        d2b->sample(1.0f, out.data());
        // Curve 0: raw streamed 5*1.0 = 5.0; after apply_loop_pose (phase 0.5, delta -10.0) = 0.0
        // Curve 1: dense at t=1.0 (frame 2 at 2 Hz) = 3.0
        // Curves 2..5: normalized quat (0, 0.6, 0, 0.8)
        float looped0 = out[0];
        d2b->apply_loop_pose(0, d2b->loop_phase(1.0f), &looped0);
        expect(near(out[0], 5.0f) && near(looped0, 0.0f) && near(out[1], 3.0f) && near(out[2], 0.0f) &&
                   near(out[3], 0.6f) && near(out[4], 0.0f) && near(out[5], 0.8f),
               "1: Tier 2b sample() + apply_loop_pose() match streamed+loop_blend, dense, and normalized const quat");
    }

    // 2. Direct Tier 1 -> Tier 2b matches stepped Tier 1 -> 2a -> 2b bit-for-bit
    {
        AnimationClip* stepped = load_clip(20);
        AnimationClip* direct = load_clip(21);
        expect(direct != nullptr && !direct->data, "2: ClipDirect starts at Tier 1");
        const auto& d_direct = direct->ensure_curves();
        const auto& d_stepped = stepped->ensure_curves();
        test::set_env("RADICAL_ANIM_PRELOAD_CURVES", "1");
        AnimationClip* preloaded = load_clip(32);
        test::set_env("RADICAL_ANIM_PRELOAD_CURVES", "0");
        expect(preloaded && preloaded->bindings_loaded() && preloaded->curves_loaded() && preloaded->data &&
                   preloaded->data->dense == d_stepped->dense && preloaded->data->constants == d_stepped->constants &&
                   preloaded->data->events.size() == 1 && preloaded->data->pptrs.size() == 1,
               "2: opt-in preload decodes curves, events and PPtrs before the first sample");
        expect(d_direct != nullptr && d_direct->curves_loaded.load(std::memory_order_acquire),
               "2: direct ensure_curves() loads full ClipData in one pass");
        bool deltas_match = d_direct->loop_deltas.size() == d_stepped->loop_deltas.size();
        for (size_t i = 0; deltas_match && i < d_direct->loop_deltas.size(); ++i) {
            const Vector4& a = d_direct->loop_deltas[i];
            const Vector4& b = d_stepped->loop_deltas[i];
            if (a.x != b.x || a.y != b.y || a.z != b.z || a.w != b.w) deltas_match = false;
        }
        expect(d_direct->bindings.size() == d_stepped->bindings.size() &&
                   d_direct->events.size() == d_stepped->events.size() &&
                   d_direct->pptrs.size() == d_stepped->pptrs.size() &&
                   d_direct->loop_blend == d_stepped->loop_blend &&
                   deltas_match &&
                   d_direct->dense == d_stepped->dense &&
                   d_direct->constants == d_stepped->constants,
               "2: direct Tier 1->2b matches stepped Tier 1->2a->2b exactly");

        std::vector<float> out_s(d_stepped->curve_count(), 0.0f);
        std::vector<float> out_d(d_direct->curve_count(), 0.0f);
        d_stepped->sample(0.5f, out_s.data());
        d_direct->sample(0.5f, out_d.data());
        expect(out_s == out_d, "2: sampled values match bit-for-bit");
    }

    // 3. DeferredSourceInfo fast path (0 object-table reloads, including genuine kOverflowSize > 1 MiB rows),
    //    saved-source replacement validation, and ScopedSourceRead fallback after release_object_table().
    {
        AnimationClip* c = load_clip(22);
        AnimationClip* c_fallback = load_clip(34);
        AnimationClip* c_overflow = load_clip(35);
        AnimationClip* c_replaced = load_clip(36);
        const ObjectInfo* oi_overflow = level0->find(35);
        expect(c != nullptr && !c->data && c_fallback != nullptr && !c_fallback->data &&
                   c_overflow != nullptr && !c_overflow->data && c_replaced != nullptr && !c_replaced->data,
               "3: ClipReleased, ClipFallbackTable, ClipOverflow, and ClipReplacedSource start at Tier 1");
        expect(oi_overflow != nullptr &&
                   (oi_overflow->size_and_type & ObjectInfo::kSizeMask) == ObjectInfo::kOverflowSize &&
                   level0->object_size(*oi_overflow) > ObjectInfo::kOverflowSize,
               "3: overflow AnimationClip row uses ObjectInfo::kOverflowSize with >1 MiB actual size");
        // Compute the first object's file offset so any metadata/object-table reload read (offset < first_obj_off)
        // is detected cleanly by the read observer.
        static uint64_t g_first_obj_off = UINT64_MAX;
        static int g_table_reloads = 0;
        g_first_obj_off = UINT64_MAX;
        g_table_reloads = 0;
        for (const ObjectInfo& oi : level0->objects()) {
            g_first_obj_off = std::min(g_first_obj_off, level0->object_offset(oi));
        }
        assets::db().release_object_table(level0);
        expect(level0->object_table_released(), "3: level0 object table released");

        serialize::set_read_observer([](const std::string& path, uint64_t off, size_t, uint64_t) {
            if (serialize::base_name(path) == "level0" && off < g_first_obj_off) g_table_reloads++;
        });
        const auto& d2a = c->ensure_bindings();
        expect(d2a != nullptr && d2a->bindings.size() == 4 && level0->object_table_released() && g_table_reloads == 0,
               "3: Tier 2a uses DeferredSourceInfo with 0 object-table reloads");

        const auto& d2b = c->ensure_curves();
        expect(d2b != nullptr && d2b->curves_loaded.load(std::memory_order_acquire) && d2b->dense.size() == 5 &&
                   level0->object_table_released() && g_table_reloads == 0,
               "3: Tier 2b uses DeferredSourceInfo with 0 object-table reloads");

        // Genuine overflow-row (> 1 MiB) clip is intentionally rejected by DeferredSourceInfo::remember()
        // because overflow rows depend on the file's side tables, so it must fall back cleanly to
        // reloading and re-releasing the object table and decode its full >1 MiB payload intact.
        const int reloads_before_ov = g_table_reloads;
        const auto& ov_2a = c_overflow->ensure_bindings();
        const auto& ov_2b = c_overflow->ensure_curves();
        expect(ov_2a != nullptr && ov_2b != nullptr && ov_2b->bindings.size() == 4 && ov_2b->dense.size() == 5 &&
                   ov_2b->events.size() == 1 && level0->object_table_released() &&
                   g_table_reloads > reloads_before_ov,
               "3: genuine kOverflowSize (>1 MiB) clip falls back cleanly to reload and re-release object table");

        // Saved-source replacement: changing c_replaced->source to path_id 22 without updating source_info
        // must reject the stale DeferredSourceInfo and load clip 22's bindings/events via fallback.
        c_replaced->source = serialize::ObjectRef{level0, 22};
        const int reloads_before_rep = g_table_reloads;
        const auto& d_rep = c_replaced->ensure_curves();
        expect(d_rep != nullptr && d_rep->curves_loaded.load(std::memory_order_acquire) &&
                   d_rep->events.size() == 1 && d_rep->pptrs.size() == 1 &&
                   g_table_reloads > reloads_before_rep && level0->object_table_released(),
               "3: replaced source without updated source_info falls back to reload and decodes new source");

        // Clearing source_info forces the ScopedSourceRead fallback to reload and re-release the object table.
        c_fallback->source_info = {};
        const int reloads_before_fb = g_table_reloads;
        const auto& d_fb = c_fallback->ensure_curves();
        serialize::set_read_observer(nullptr);
        expect(d_fb != nullptr && d_fb->curves_loaded.load(std::memory_order_acquire) && d_fb->dense.size() == 5 &&
                   level0->object_table_released() && g_table_reloads > reloads_before_fb,
               "3: missing DeferredSourceInfo falls back to reloading and re-releasing the object table");

        expect(level0->ensure_object_table(), "3: restore level0 object table for remaining tests");
    }

    // 4. Runtime add_event() and clone_clip() on Tier-1 clips
    {
        AnimationClip* cm = load_clip(23);
        expect(cm != nullptr && !cm->data && !cm->has_events, "4: ClipMutate starts at Tier 1 with no events");
        const uint64_t ver_before = cm->data_version;
        anim::Event ev;
        ev.time = 0.5f;
        ev.function = "RuntimeAdded";
        cm->add_event(ev);
        expect(!cm->source && cm->has_events && cm->data != nullptr && cm->data->events.size() == 1 &&
                   cm->data->events[0].function == "RuntimeAdded" && cm->data->loop_blend &&
                   cm->data->dense.size() == 5 && cm->data_version != ver_before,
               "4: add_event() on Tier-1 clip loads curves, preserves loop_blend, clears source, and bumps version");

        AnimationClip* cc = load_clip(24);
        expect(cc != nullptr && !cc->data, "4: ClipClone starts at Tier 1");
        AnimationClip* full_clone = cc->clone_clip("ClipCloneFull", INT32_MIN, INT32_MAX, false);
        expect(full_clone != nullptr && full_clone->data != nullptr &&
                   full_clone->data->curves_loaded.load(std::memory_order_acquire) &&
                   near(full_clone->start_time, 0.0f) && near(full_clone->stop_time, 2.0f) &&
                   full_clone->has_pptr_curves && full_clone->has_events,
               "4: full clone_clip() on Tier-1 clip populates curves and copies start/stop/has_pptr/has_events");

        AnimationClip* range_clone = cc->clone_clip("ClipCloneRange", 0, 30, false);
        expect(range_clone != nullptr && range_clone->data != nullptr &&
                   near(range_clone->start_time, 0.0f) && near(range_clone->stop_time, 1.0f) &&
                   range_clone->has_pptr_curves && range_clone->has_events && range_clone->data->events.size() == 1,
               "4: range clone_clip() resamples curves and sets start/stop/has_pptr/has_events");
        retire_object(range_clone);
        retire_object(full_clone);
    }

    // 5. UnloadUnusedAssets reachability on Tier-1 clips (PPtr + Event refs kept alive; plain clip stays Tier 1)
    {
        Object* pptr_target = assets::load(assets::db().find(level0, 10));
        Object* event_target = assets::load(assets::db().find(level0, 11));
        Object* unused_target = assets::load(assets::db().find(level0, 12));
        expect(pptr_target && event_target && unused_target, "5: loaded PPtr, Event, and unused TextAssets");
        const int32_t pptr_id = pptr_target->instance_id;
        const int32_t event_id = event_target->instance_id;
        const int32_t unused_id = unused_target->instance_id;

        AnimationClip* reach_clip = load_clip(25);
        AnimationClip* plain_clip = load_clip(26);
        expect(reach_clip && !reach_clip->data && reach_clip->has_pptr_curves && reach_clip->has_events,
               "5: ClipReach is Tier 1 with has_pptr_curves && has_events");
        expect(plain_clip && !plain_clip->data && !plain_clip->has_pptr_curves && !plain_clip->has_events,
               "5: ClipPlain is Tier 1 with !has_pptr_curves && !has_events");

        auto* go = new GameObject();
        go->name = "ReachHolder";
        auto* tr = new Transform();
        go->add_component(tr);
        auto* ctrl = new RuntimeAnimatorController();
        ctrl->clips = {reach_clip, plain_clip};
        auto* animator = new Animator();
        animator->controller = ctrl;
        go->add_component(animator);

        // Release the object table first to verify UnloadUnusedAssets works even on scene-embedded Tier-1 clips.
        assets::db().release_object_table(level0);
        auto* mask = new AvatarMask();
        auto active = reinterpret_cast<bool (*)(intptr_t, int32_t)>(icalls::registered_for_test(
            "UnityEngine.AvatarMask::GetHumanoidBodyPartActive_Injected(System.IntPtr,UnityEngine.AvatarMaskBodyPart)"));
        expect(active && !active(0, 0) && active(intptr_t(mask), 0), "null mask is inactive and live mask defaults on");
        const auto mask_id = mask->instance_id;
        const auto avatar_id = (new Avatar())->instance_id;
        auto* used = new Avatar();
        animator->set_avatar(used);
        player::unload_unused_assets();
        expect(!find_object(mask_id) && !find_object(avatar_id) && animator->avatar() == used,
               "unused runtime mask and avatar unload while a bound avatar stays live");

        expect(find_object(pptr_id) != nullptr, "5: UnloadUnusedAssets keeps PPtr target referenced by Tier-1 clip");
        expect(find_object(event_id) != nullptr, "5: UnloadUnusedAssets keeps AnimationEvent target referenced by Tier-1 clip");
        expect(find_object(unused_id) == nullptr, "5: UnloadUnusedAssets still unloads unreferenced asset");
        expect(reach_clip->data != nullptr && !reach_clip->data->curves_loaded.load(std::memory_order_acquire),
               "5: UnloadUnusedAssets promotes Tier-1 ref-bearing clip only to Tier 2a (curves stay unloaded)");
        expect(plain_clip->data == nullptr,
               "5: UnloadUnusedAssets leaves plain Tier-1 clip (no PPtrs, no events) at Tier 1");

        player::destroy_immediate(go);
        retire_object(ctrl);
        flush_graveyard();
        expect(level0->ensure_object_table(), "5: restore level0 object table");
    }

    // 6. Retiring a Tier-1 clip clears source and prevents reload
    {
        AnimationClip* cr = load_clip(27);
        expect(cr != nullptr && !cr->data && bool(cr->source), "6: ClipRetire starts at Tier 1 with valid source");
        retire_object(cr);
        expect(!cr->source && !cr->data && !cr->ensure_bindings() && !cr->ensure_curves(),
               "6: retiring Tier-1 clip clears source and prevents reload");
        flush_graveyard();
    }

    // 7. Tier-1 ParameterCurvePlan: SetFloat / SetFloatDamp / parameter_controlled_by_curve without Tier-2a
    //    ensure_bindings(), across base controllers, depth >= 2 AnimatorOverrideController chains, unrelated
    //    clip retirements, and bound-Animator release-to-default transitions.
    {
        const uint32_t h_curve = anim::crc32("CurveParam");
        const uint32_t h_plain = anim::crc32("PlainParam");
        const uint32_t h_not_curve = anim::crc32("NotCurveParam");
        const uint32_t h_int_param = anim::crc32("IntParam");

        AnimationClip* c_driven = load_clip(28);
        AnimationClip* c_plain_a = load_clip(29);
        AnimationClip* c_plain_b = load_clip(30);
        AnimationClip* c_unrelated = load_clip(31);
        expect(c_driven && c_plain_a && c_plain_b && c_unrelated, "7: loaded Tier-1 clips for parameter-curve test");
        if (!c_driven || !c_plain_a || !c_plain_b || !c_unrelated) return 1;

        expect(c_driven->param_curve_hashes_loaded && c_driven->param_curve_hashes.size() == 1 &&
                   c_driven->param_curve_hashes[0] == h_curve && !c_driven->bindings_loaded() && !c_driven->data,
               "7: Tier-1 load extracts exact Animator float parameter curve hashes (ignoring child path & isInt)");
        expect(c_plain_a->param_curve_hashes_loaded && c_plain_a->param_curve_hashes.empty() &&
                   !c_plain_a->bindings_loaded() && !c_plain_a->data,
               "7: Tier-1 plain clip has empty param_curve_hashes without loading ClipData");

        auto make_state = [](const char* name, uint32_t clip_idx) {
            anim::State st;
            st.name_hash = st.path_hash = st.full_path_hash = anim::crc32(name);
            anim::BlendTree bt;
            anim::BlendNode bn;
            bn.clip_index = clip_idx;
            bn.duration = 2.0f;
            bt.nodes.push_back(bn);
            st.blend_trees.push_back(std::move(bt));
            st.blend_tree_index.push_back(0);
            return st;
        };

        auto* base_ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
        base_ctrl->clips = {c_plain_a, c_driven, c_plain_b};
        auto cdata = std::make_shared<anim::ControllerData>();
        cdata->parameters = {
            {h_curve, anim::kParamFloat, 2.0f, 0, false},
            {h_plain, anim::kParamFloat, 1.0f, 0, false},
            {h_not_curve, anim::kParamFloat, 3.0f, 0, false},
            {h_int_param, anim::kParamInt, 0.0f, 4, false},
        };
        anim::StateMachine sm;
        sm.states = {make_state("Plain", 0), make_state("Driven", 1)};
        cdata->state_machines.push_back(std::move(sm));
        cdata->layers.push_back(anim::Layer{});
        cdata->finalize();
        base_ctrl->data = cdata;

        auto* go = new GameObject();
        go->name = "ParamCurveTier1Host";
        go->add_component(new Transform());
        auto* animator = new Animator();
        animator->controller = base_ctrl;
        go->add_component(animator);

        auto all_clips_tier1 = [&]() {
            return !c_driven->bindings_loaded() && !c_driven->data && !c_plain_a->bindings_loaded() &&
                   !c_plain_a->data && !c_plain_b->bindings_loaded() && !c_plain_b->data;
        };

        // 7a. Base controller: parameter_controlled_by_curve / SetFloat / SetFloatDamp stay at Tier 1.
        expect(anim::parameter_controlled_by_curve(animator, int32_t(h_curve)) &&
                   !anim::parameter_controlled_by_curve(animator, int32_t(h_plain)) &&
                   !anim::parameter_controlled_by_curve(animator, int32_t(h_not_curve)) &&
                   !anim::parameter_controlled_by_curve(animator, int32_t(h_int_param)),
               "7a: base controller detects only true float parameter curve");
        expect(!anim::set_float(animator, int32_t(h_curve), 19.0f) &&
                   near(anim::get_float(animator, int32_t(h_curve)), 2.0f),
               "7a: SetFloat rejected on curve-driven parameter");
        anim::set_float_damp(animator, int32_t(h_curve), 23.0f, 0.1f, 0.2f);
        expect(near(anim::get_float(animator, int32_t(h_curve)), 2.0f),
               "7a: SetFloatDamp ignored on curve-driven parameter");
        expect(anim::set_float(animator, int32_t(h_plain), 7.0f) &&
                   anim::set_float(animator, int32_t(h_not_curve), 9.0f) &&
                   near(anim::get_float(animator, int32_t(h_plain)), 7.0f) &&
                   near(anim::get_float(animator, int32_t(h_not_curve)), 9.0f),
               "7a: SetFloat succeeds on non-curve parameters");
        anim::set_float_damp(animator, int32_t(h_plain), 15.0f, 0.1f, 0.1f);
        expect(anim::get_float(animator, int32_t(h_plain)) > 7.0f &&
                   anim::get_float(animator, int32_t(h_plain)) < 15.0f,
               "7a: SetFloatDamp eases non-curve parameter");
        expect(all_clips_tier1() && base_ctrl->binding_plan == nullptr && base_ctrl->param_curve_plan != nullptr,
               "7a: SetFloat/SetFloatDamp/parameter_controlled_by_curve NEVER trigger ensure_bindings() or binding_plan");

        // 7b. Unrelated clip retirement bumps anim_asset_retire_epoch() without triggering ensure_bindings().
        const anim::ParameterCurvePlan* base_plan_ptr = base_ctrl->param_curve_plan.get();
        retire_object(c_unrelated);
        flush_graveyard();
        expect(anim::parameter_controlled_by_curve(animator, int32_t(h_curve)) &&
                   anim::set_float(animator, int32_t(h_plain), 11.0f) &&
                   base_ctrl->param_curve_plan.get() == base_plan_ptr && all_clips_tier1() &&
                   base_ctrl->binding_plan == nullptr,
               "7b: unrelated clip retirement revalidates Tier-1 ParameterCurvePlan in place without ensure_bindings()");

        // 7c. Depth-4 AnimatorOverrideController chain (ov3 -> ov2 -> ov1 -> base_ctrl) stays at Tier 1 and hits fast path.
        auto* ov1 = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
        ov1->base_controller = base_ctrl;
        ov1->overrides.set_override(c_driven, c_plain_a);
        auto* ov2 = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
        ov2->base_controller = ov1;
        auto* ov3 = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
        ov3->base_controller = ov2;

        anim::set_controller(animator, ov3);
        expect(!anim::parameter_controlled_by_curve(animator, int32_t(h_curve)) &&
                   anim::set_float(animator, int32_t(h_curve), 14.0f) &&
                   near(anim::get_float(animator, int32_t(h_curve)), 14.0f),
               "7c: depth-4 override chain releases curve control without ensure_bindings()");
        const anim::ParameterCurvePlan* ov3_plan_ptr = ov3->param_curve_plan.get();
        anim::set_float(animator, int32_t(h_curve), 16.0f);
        anim::set_float_damp(animator, int32_t(h_curve), 20.0f, 0.1f, 0.1f);
        expect(ov3_plan_ptr != nullptr && ov3->param_curve_plan.get() == ov3_plan_ptr && all_clips_tier1() &&
                   ov3->binding_plan == nullptr,
               "7c: repeated SetFloat/SetFloatDamp on depth-4 override chain hit cached plan with zero ensure_bindings()");

        // Mutating an intermediate override controller in the chain invalidates ov3's plan cleanly (still Tier 1).
        ov1->overrides.set_override(c_driven, nullptr);
        expect(anim::parameter_controlled_by_curve(animator, int32_t(h_curve)) &&
                   !anim::set_float(animator, int32_t(h_curve), 99.0f) && all_clips_tier1() &&
                   ov3->binding_plan == nullptr,
               "7c: intermediate override mutation restores curve detection while keeping all clips at Tier 1");

        // 7d. Bound Animator release-to-default & rebind_kept semantics through depth-4 override chain.
        anim::set_controller(animator, base_ctrl);
        anim::play(animator, int32_t(anim::crc32("Driven")), 0, 0.0f, false);
        anim::update_one(animator, 0.0f);
        expect(near(anim::get_float(animator, int32_t(h_curve)), 5.0f),
               "7d: evaluated Animator drives float parameter from curve");

        ov1->overrides.set_override(c_driven, c_plain_a);
        anim::set_controller(animator, ov3);
        expect(near(anim::get_float(animator, int32_t(h_curve)), 2.0f) &&
                   !anim::parameter_controlled_by_curve(animator, int32_t(h_curve)),
               "7d: depth-4 override removing last curve releases bound Animator parameter to authored default");
        expect(anim::set_float(animator, int32_t(h_curve), 21.0f), "7d: script write succeeds after release");
        anim::play(animator, int32_t(anim::crc32("Driven")), 0, 0.0f, false);
        anim::update_one(animator, 0.0f);
        expect(near(anim::get_float(animator, int32_t(h_curve)), 21.0f),
               "7d: removed curve slot does not overwrite script value on subsequent evaluation");

        ov1->overrides.set_override(c_driven, nullptr);
        expect(anim::parameter_controlled_by_curve(animator, int32_t(h_curve)),
               "7d: clearing intermediate override restores curve control on bound Animator");
        anim::update_one(animator, 0.0f);
        expect(near(anim::get_float(animator, int32_t(h_curve)), 5.0f),
               "7d: re-enabled curve drives parameter again on subsequent evaluation");

        // 7e. Bound Animator whose base controller had NO parameter curves gains one via override.
        {
            auto* plain_base = new RuntimeAnimatorController(ClassID::AnimatorController);
            plain_base->clips = {c_plain_a};
            auto pdata = std::make_shared<anim::ControllerData>();
            pdata->parameters = {{h_curve, anim::kParamFloat, 2.0f, 0, false}};
            anim::StateMachine psm;
            psm.states = {make_state("Plain", 0)};
            pdata->state_machines.push_back(std::move(psm));
            pdata->layers.push_back(anim::Layer{});
            pdata->finalize();
            plain_base->data = pdata;

            auto* ov_add = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
            ov_add->base_controller = plain_base;

            auto* go_add = new GameObject();
            go_add->name = "OverrideAddCurveHost";
            go_add->add_component(new Transform());
            auto* a_add = new Animator();
            a_add->controller = ov_add;
            go_add->add_component(a_add);

            anim::update_one(a_add, 0.0f);
            expect(!anim::parameter_controlled_by_curve(a_add, int32_t(h_curve)) &&
                       anim::set_float(a_add, int32_t(h_curve), 13.0f),
                   "7e: bound Animator with no base curves accepts SetFloat");
            ov_add->overrides.set_override(c_plain_a, c_driven);
            expect(anim::parameter_controlled_by_curve(a_add, int32_t(h_curve)) &&
                       !anim::set_float(a_add, int32_t(h_curve), 99.0f),
                   "7e: override adding curve blocks SetFloat and rebinds bound Animator");
            anim::update_one(a_add, 0.0f);
            expect(near(anim::get_float(a_add, int32_t(h_curve)), 5.0f),
                   "7e: newly added curve drives bound Animator parameter on next evaluation");

            // Mutating base_controller: swap, null, and 2-node cycle must not crash or return stale plan.
            auto* ov_cyc = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
            ov_add->base_controller = ov_cyc;
            ov_cyc->base_controller = ov_add;
            expect(!anim::parameter_controlled_by_curve(a_add, int32_t(h_curve)),
                   "7e: 2-node override cycle terminates cleanly without controlling parameter");
            ov_cyc->base_controller = nullptr;
            ov_add->base_controller = nullptr;
            expect(!anim::parameter_controlled_by_curve(a_add, int32_t(h_curve)),
                   "7e: nulling base_controller terminates cleanly");
            ov_add->base_controller = base_ctrl;
            expect(anim::parameter_controlled_by_curve(a_add, int32_t(h_curve)),
                   "7e: swapping base_controller to curve-bearing base updates plan");

            player::destroy_immediate(go_add);
            retire_object(ov_cyc);
            retire_object(ov_add);
            retire_object(plain_base);
            flush_graveyard();
        }

        // 7f. Corrupt Tier-1 clip: if Tier-2a ensure_bindings() fails / clears bindings after Tier-1
        //     ParameterCurvePlan cached param_curve_hashes, param_curve_hashes must be cleared and
        //     clip_data_mutation_epoch bumped so ParameterCurvePlan reconciles and stops rejecting SetFloat.
        {
            auto* c_corrupt = new AnimationClip();
            c_corrupt->name = "CorruptTier1Clip";
            c_corrupt->source = serialize::ObjectRef{level0, 999999};  // missing path_id -> load_bindings_slow returns null
            c_corrupt->param_curve_hashes = {h_curve};
            c_corrupt->param_curve_hashes_loaded = true;

            auto* corrupt_ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
            corrupt_ctrl->clips = {c_corrupt};
            auto ccd = std::make_shared<anim::ControllerData>();
            ccd->parameters = {{h_curve, anim::kParamFloat, 2.0f, 0, false}};
            anim::StateMachine csm;
            csm.states = {make_state("Corrupt", 0)};
            ccd->state_machines.push_back(std::move(csm));
            ccd->layers.push_back(anim::Layer{});
            ccd->finalize();
            corrupt_ctrl->data = ccd;

            auto* go_c = new GameObject();
            go_c->name = "CorruptTier1Host";
            go_c->add_component(new Transform());
            auto* a_c = new Animator();
            a_c->controller = corrupt_ctrl;
            go_c->add_component(a_c);

            expect(anim::parameter_controlled_by_curve(a_c, int32_t(h_curve)),
                   "7f: before Tier-2a load, Tier-1 hash reports curve control");
            const uint64_t mut_before = anim::clip_data_mutation_epoch();
            (void)c_corrupt->ensure_bindings();
            expect(c_corrupt->bindings_loaded() && c_corrupt->param_curve_hashes.empty() &&
                       anim::clip_data_mutation_epoch() != mut_before,
                   "7f: failed Tier-2a load clears stale param_curve_hashes and bumps mutation epoch");
            expect(!anim::parameter_controlled_by_curve(a_c, int32_t(h_curve)) &&
                       anim::set_float(a_c, int32_t(h_curve), 17.0f) &&
                       near(anim::get_float(a_c, int32_t(h_curve)), 17.0f),
                   "7f: ParameterCurvePlan reconciles and allows SetFloat after failed Tier-2a load");

            player::destroy_immediate(go_c);
            retire_object(corrupt_ctrl);
            retire_object(c_corrupt);
            flush_graveyard();
        }

        player::destroy_immediate(go);
        retire_object(ov3);
        retire_object(ov2);
        retire_object(ov1);
        retire_object(base_ctrl);
        flush_graveyard();
    }

    flush_graveyard();
    fs::remove_all(root, ec);

    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
