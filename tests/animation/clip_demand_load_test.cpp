// Serialized demand-load tests for AnimationClip (Tier 1 header -> Tier 2a bindings -> Tier 2b curves):
// 1. Tier 1 -> Tier 2a -> Tier 2b transition, loop_blend endpoints, and pre-normalized constant quaternions.
// 2. Direct Tier 1 -> Tier 2b decode matches stepped Tier 1 -> 2a -> 2b bit-for-bit.
// 3. ScopedObjectTable reloads and re-releases a scene file's object table after release_object_table().
// 4. Runtime add_event(), set_events(), and clone_clip() (full + range) on Tier-1 clips preserve curves and loop_blend.
// 5. Resources.UnloadUnusedAssets() keeps PPtr and AnimationEvent object references alive on Tier-1 clips without
//    loading curve arrays (Tier 2b), and leaves plain Tier-1 clips (no PPtrs, no events) at Tier 1.
// 6. Retiring a Tier-1 clip clears source and prevents subsequent demand loads.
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
#include "animation/data.h"
#include "animation/objects.h"
#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "core/object.h"
#include "player/player.h"
#include "serialize/asset_db.h"
#include "test_assert.h"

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
        {2, "bool", "m_LoopBlend", 1, kAlign},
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
    // plus optional 0.0f index for PPtr curve.
    std::vector<float> consts = {0.0f, 3.0f, 0.0f, 4.0f};
    if (spec.pptr_path_id != 0) consts.push_back(0.0f);
    push_le32(p, uint32_t(consts.size()));
    for (float v : consts) push_f32(p, v);

    // m_StartTime, m_StopTime, m_LoopTime, m_LoopBlend
    push_f32(p, spec.start_time);
    push_f32(p, spec.stop_time);
    p.push_back(spec.loop_time ? 1 : 0);
    p.push_back(spec.loop_blend ? 1 : 0);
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
    if (spec.pptr_path_id != 0) binds.push_back({0u, 0u, 212, anim::kCustomSpriteRenderer, 1, 0});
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

int main() {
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
    const std::vector<ObjSpec> level0_objs = {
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

    // 3. ScopedObjectTable after release_object_table()
    {
        AnimationClip* c = load_clip(22);
        expect(c != nullptr && !c->data, "3: ClipReleased starts at Tier 1");
        assets::db().release_object_table(level0);
        expect(level0->object_table_released(), "3: level0 object table released");

        const auto& d2a = c->ensure_bindings();
        expect(d2a != nullptr && d2a->bindings.size() == 4 && level0->object_table_released(),
               "3: Tier 2a succeeds after table release and re-releases the table");

        const auto& d2b = c->ensure_curves();
        expect(d2b != nullptr && d2b->curves_loaded.load(std::memory_order_acquire) && d2b->dense.size() == 5 &&
                   level0->object_table_released(),
               "3: Tier 2b succeeds after table release and re-releases the table");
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
        player::unload_unused_assets();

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

    flush_graveyard();
    fs::remove_all(root, ec);

    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
