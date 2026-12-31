// Headless unit tests for ClassID 210 SortingGroup:
// 1. Serialized deserialization via AssetDatabase (both Unity 6 layout with m_SortAtRoot and Unity 2020 layout
//    without m_SortAtRoot, plus m_SortingLayer fallback when m_SortingLayerID == 0).
// 2. Runtime/icall unity: deserialized SortingGroup immediately populates SortingGroup.* and Renderer.sortingGroup*
//    icalls, Behaviour.enabled / isActiveAndEnabled, and GetSortingGroupByIndex.
// 3. player::instantiate() clones SortingGroup fields accurately.
// 4. Strict total order (irreflexivity, asymmetry, transitivity) and atomic nested/sortAtRoot semantics of
//    render::detail::full_sort_item_less_grouped().
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "assets/assets.h"
#include "assets/settings.h"
#include "core/object.h"
#include "player/player.h"
#include "render/scene_internal.h"
#include "render/sprite.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"
#include "test_assert.h"
#include "test_runner.h"

namespace {

using namespace radical;
using namespace radical::render;
using radical::test::expect;
using radical::test::expect_eq;
using radical::test::test_icall;
namespace fs = std::filesystem;

struct FakeWrapper {
    intptr_t cached_ptr = 0;
};

std::vector<std::unique_ptr<FakeWrapper>> g_wrappers;
std::vector<Il2CppObject*> g_handles;

Il2CppObject* make_wrapper(Object* native) {
    auto w = std::make_unique<FakeWrapper>();
    Il2CppObject* obj = reinterpret_cast<Il2CppObject*>(w.get());
    if (native) managed::bind_wrapper(native, obj);
    g_wrappers.push_back(std::move(w));
    return obj;
}

Il2CppObject* resolve_handle(intptr_t handle) {
    const uintptr_t idx = uintptr_t(handle);
    if (idx == 0 || idx > g_handles.size()) return nullptr;
    return g_handles[idx - 1];
}

void setup_fake_il2cpp() {
    il2cpp::il2cpp_object_get_class = [](Il2CppObject*) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_gc_alloc_fixed = [](size_t n) { return std::calloc(1, n); };
    il2cpp::il2cpp_gc_wbarrier_set_field = [](Il2CppObject*, void** slot, void* value) { *slot = value; };
    il2cpp::il2cpp_object_new = [](const Il2CppClass*) -> Il2CppObject* { return make_wrapper(nullptr); };
    il2cpp::il2cpp_gchandle_new = [](Il2CppObject* obj, bool) -> Il2CppGCHandle {
        g_handles.push_back(obj);
        return reinterpret_cast<Il2CppGCHandle>(uintptr_t(g_handles.size()));
    };
    il2cpp::il2cpp_gchandle_get_target = [](Il2CppGCHandle h) -> Il2CppObject* {
        return resolve_handle(reinterpret_cast<intptr_t>(h));
    };
    il2cpp::il2cpp_gchandle_free = [](Il2CppGCHandle) {};
}

// --- Minimal synthetic SerializedFile + RTTS builder ----------------------------------------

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
void push_rtts_str(std::vector<uint8_t>& b, const std::string& s) {
    push_le32(b, uint32_t(s.size()));
    b.insert(b.end(), s.begin(), s.end());
}
void push_unity_str(std::vector<uint8_t>& b, const std::string& s) {
    push_le32(b, uint32_t(s.size()));
    b.insert(b.end(), s.begin(), s.end());
    while (b.size() % 4) b.push_back(0);
}
void push_pptr(std::vector<uint8_t>& b, int32_t file_id, int64_t path_id) {
    push_le32(b, uint32_t(file_id));
    push_le64(b, uint64_t(path_id));
}

struct NodeSpec {
    uint8_t level;
    const char* type;
    const char* name;
    int32_t byte_size;
    uint32_t meta_flag;
};

struct ObjSpec {
    int64_t path_id;
    int32_t class_id;
    std::vector<uint8_t> payload;
};

std::vector<uint8_t> build_schema(const char* unity_ver, bool with_sort_at_root) {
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
    const std::vector<NodeSpec> tag_nodes = {
        {0, "TagManager", "Base", -1, 0},
        {1, "vector", "tags", -1, 0},
        {2, "Array", "Array", -1, 0},
        {3, "int", "size", 4, 0},
        {3, "string", "data", -1, 0},
        {4, "Array", "Array", -1, kAlign},
        {5, "int", "size", 4, 0},
        {5, "char", "data", 1, 0},
        {1, "vector", "layers", -1, 0},
        {2, "Array", "Array", -1, 0},
        {3, "int", "size", 4, 0},
        {3, "string", "data", -1, 0},
        {4, "Array", "Array", -1, kAlign},
        {5, "int", "size", 4, 0},
        {5, "char", "data", 1, 0},
        {1, "vector", "m_SortingLayers", -1, 0},
        {2, "Array", "Array", -1, 0},
        {3, "int", "size", 4, 0},
        {3, "SortingLayerEntry", "data", -1, 0},
        {4, "string", "name", -1, 0},
        {5, "Array", "Array", -1, kAlign},
        {6, "int", "size", 4, 0},
        {6, "char", "data", 1, 0},
        {4, "unsigned int", "uniqueID", 4, 0},
    };
    const std::vector<NodeSpec> go_nodes = {
        {0, "GameObject", "Base", -1, 0},
        {1, "vector", "m_Component", -1, 0},
        {2, "Array", "Array", -1, 0},
        {3, "int", "size", 4, 0},
        {3, "ComponentPair", "data", 12, 0},
        {4, "PPtr<Component>", "component", 12, 0},
        {5, "int", "m_FileID", 4, 0},
        {5, "SInt64", "m_PathID", 8, 0},
        {1, "unsigned int", "m_Layer", 4, 0},
        {1, "string", "m_Name", -1, 0},
        {2, "Array", "Array", -1, kAlign},
        {3, "int", "size", 4, 0},
        {3, "char", "data", 1, 0},
        {1, "UInt16", "m_Tag", 2, 0},
        {1, "bool", "m_IsActive", 1, kAlign},
    };
    const std::vector<NodeSpec> tr_nodes = {
        {0, "Transform", "Base", -1, 0},
        {1, "PPtr<GameObject>", "m_GameObject", 12, 0},
        {2, "int", "m_FileID", 4, 0},
        {2, "SInt64", "m_PathID", 8, 0},
        {1, "Quaternionf", "m_LocalRotation", 16, 0},
        {2, "float", "x", 4, 0},
        {2, "float", "y", 4, 0},
        {2, "float", "z", 4, 0},
        {2, "float", "w", 4, 0},
        {1, "Vector3f", "m_LocalPosition", 12, 0},
        {2, "float", "x", 4, 0},
        {2, "float", "y", 4, 0},
        {2, "float", "z", 4, 0},
        {1, "Vector3f", "m_LocalScale", 12, 0},
        {2, "float", "x", 4, 0},
        {2, "float", "y", 4, 0},
        {2, "float", "z", 4, 0},
        {1, "vector", "m_Children", -1, 0},
        {2, "Array", "Array", -1, 0},
        {3, "int", "size", 4, 0},
        {3, "PPtr<Transform>", "data", 12, 0},
        {4, "int", "m_FileID", 4, 0},
        {4, "SInt64", "m_PathID", 8, 0},
        {1, "PPtr<Transform>", "m_Father", 12, 0},
        {2, "int", "m_FileID", 4, 0},
        {2, "SInt64", "m_PathID", 8, 0},
    };
    std::vector<NodeSpec> sg_nodes = {
        {0, "SortingGroup", "Base", with_sort_at_root ? 22 : 21, 0},
        {1, "PPtr<GameObject>", "m_GameObject", 12, 0},
        {2, "int", "m_FileID", 4, 0},
        {2, "SInt64", "m_PathID", 8, 0},
        {1, "UInt8", "m_Enabled", 1, kAlign},
        {1, "int", "m_SortingLayerID", 4, 0},
        {1, "SInt16", "m_SortingLayer", 2, 0},
        {1, "SInt16", "m_SortingOrder", 2, with_sort_at_root ? 0u : kAlign},
    };
    if (with_sort_at_root) {
        sg_nodes.push_back({1, "bool", "m_SortAtRoot", 1, kAlign});
    }

    struct ClassDef {
        int32_t id;
        const char* name;
        const std::vector<NodeSpec>* nodes;
    };
    const ClassDef classes[] = {
        {1, "GameObject", &go_nodes},
        {4, "Transform", &tr_nodes},
        {78, "TagManager", &tag_nodes},
        {141, "BuildSettings", &bs_nodes},
        {210, "SortingGroup", &sg_nodes},
    };

    std::vector<std::string> strings;
    auto sid = [&](const std::string& s) -> uint32_t {
        for (size_t i = 0; i < strings.size(); ++i)
            if (strings[i] == s) return uint32_t(i);
        strings.push_back(s);
        return uint32_t(strings.size() - 1);
    };
    sid("");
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
    push_rtts_str(out, unity_ver);
    push_rtts_str(out, "synthetic sorting_group schema");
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

std::vector<uint8_t> build_serialized_file(const char* unity_ver, const std::vector<ObjSpec>& objs) {
    std::vector<uint8_t> meta;
    meta.insert(meta.end(), unity_ver, unity_ver + std::strlen(unity_ver) + 1);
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
    while (meta.size() % 4) meta.push_back(0);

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

void write_bytes(const fs::path& p, const std::vector<uint8_t>& bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
}

std::vector<uint8_t> encode_build_settings() {
    std::vector<uint8_t> b;
    push_le32(b, 2);  // scenes: level0 (Unity 6) and level1 (Unity 2020/2021)
    push_unity_str(b, "Assets/SceneU6.unity");
    push_unity_str(b, "Assets/SceneU2020.unity");
    return b;
}

std::vector<uint8_t> encode_tag_manager() {
    std::vector<uint8_t> b;
    push_le32(b, 0);  // tags
    push_le32(b, 0);  // layers
    // Sorting layers: Background(100, order 0), Default(0, order 1), Mid(200, order 2), Foreground(300, order 3)
    push_le32(b, 4);
    push_unity_str(b, "Background");
    push_le32(b, 100);
    push_unity_str(b, "Default");
    push_le32(b, 0);
    push_unity_str(b, "Mid");
    push_le32(b, 200);
    push_unity_str(b, "Foreground");
    push_le32(b, 300);
    return b;
}

std::vector<uint8_t> encode_game_object(const std::string& name, const std::vector<int64_t>& comp_paths,
                                        bool active = true) {
    std::vector<uint8_t> b;
    push_le32(b, uint32_t(comp_paths.size()));
    for (int64_t pid : comp_paths) push_pptr(b, 0, pid);
    push_le32(b, 0);  // m_Layer
    push_unity_str(b, name);
    push_le16(b, 0);  // m_Tag
    b.push_back(active ? 1 : 0);
    while (b.size() % 4) b.push_back(0);
    return b;
}

std::vector<uint8_t> encode_transform(int64_t go_path) {
    std::vector<uint8_t> b;
    push_pptr(b, 0, go_path);
    auto push_f = [&](float v) {
        uint32_t bits = 0;
        std::memcpy(&bits, &v, 4);
        push_le32(b, bits);
    };
    push_f(0); push_f(0); push_f(0); push_f(1);  // rotation
    push_f(0); push_f(0); push_f(0);             // position
    push_f(1); push_f(1); push_f(1);             // scale
    push_le32(b, 0);                             // children
    push_pptr(b, 0, 0);                          // father
    return b;
}

std::vector<uint8_t> encode_sorting_group(int64_t go_path, bool enabled, int32_t layer_id, int16_t layer_val,
                                          int16_t order, bool with_sort_at_root, bool sort_at_root) {
    std::vector<uint8_t> b;
    push_pptr(b, 0, go_path);
    b.push_back(enabled ? 1 : 0);
    while (b.size() % 4) b.push_back(0);  // m_Enabled align
    push_le32(b, uint32_t(layer_id));
    push_le16(b, uint16_t(layer_val));
    push_le16(b, uint16_t(order));
    if (with_sort_at_root) {
        b.push_back(sort_at_root ? 1 : 0);
        while (b.size() % 4) b.push_back(0);  // m_SortAtRoot align
    }
    return b;
}

void test_deserialization_and_icalls() {
    auto sg_get_layer = test_icall<int32_t (*)(intptr_t)>(
        "UnityEngine.Rendering.SortingGroup::get_sortingLayerID_Injected(System.IntPtr)");
    auto sg_get_order = test_icall<int32_t (*)(intptr_t)>(
        "UnityEngine.Rendering.SortingGroup::get_sortingOrder_Injected(System.IntPtr)");
    auto sg_get_root = test_icall<bool (*)(intptr_t)>(
        "UnityEngine.Rendering.SortingGroup::get_sortAtRoot_Injected(System.IntPtr)");
    auto sg_get_idx = test_icall<int32_t (*)(intptr_t)>(
        "UnityEngine.Rendering.SortingGroup::get_index_Injected(System.IntPtr)");
    auto sg_get_gid = test_icall<int32_t (*)(intptr_t)>(
        "UnityEngine.Rendering.SortingGroup::get_sortingGroupID_Injected(System.IntPtr)");
    auto sg_get_gorder = test_icall<int32_t (*)(intptr_t)>(
        "UnityEngine.Rendering.SortingGroup::get_sortingGroupOrder_Injected(System.IntPtr)");
    auto sg_by_idx = test_icall<intptr_t (*)(int32_t)>(
        "UnityEngine.Rendering.SortingGroup::GetSortingGroupByIndex_Injected(System.Int32)");
    auto beh_get_enabled = test_icall<bool (*)(intptr_t)>("UnityEngine.Behaviour::get_enabled_Injected(System.IntPtr)");
    auto beh_set_enabled = test_icall<void (*)(intptr_t, bool)>(
        "UnityEngine.Behaviour::set_enabled_Injected(System.IntPtr,System.Boolean)");
    auto beh_get_active = test_icall<bool (*)(intptr_t)>(
        "UnityEngine.Behaviour::get_isActiveAndEnabled_Injected(System.IntPtr)");
    auto rend_sg_id = test_icall<int32_t (*)(intptr_t)>("UnityEngine.Renderer::get_sortingGroupID_Injected(System.IntPtr)");
    auto rend_sg_order = test_icall<int32_t (*)(intptr_t)>(
        "UnityEngine.Renderer::get_sortingGroupOrder_Injected(System.IntPtr)");
    auto rend_sg_key = test_icall<uint32_t (*)(intptr_t)>(
        "UnityEngine.Renderer::get_sortingGroupKey_Injected(System.IntPtr)");
    if (radical::test::g_failures) return;

    const fs::path root = fs::temp_directory_path() / "radical_sorting_group_test";
    std::error_code ec;
    fs::remove_all(root, ec);

    const fs::path data_dir = root / "data";
    const fs::path schema_dir = root / "schemas";
    // Both Unity 6 (with m_SortAtRoot) and Unity 2020/2021 (without m_SortAtRoot) schemas in one database.
    write_bytes(schema_dir / "6000.0.60f1.bin", build_schema("6000.0.60f1", true));
    write_bytes(schema_dir / "2021.3.45f1.bin", build_schema("2021.3.45f1", false));
    write_bytes(data_dir / "globalgamemanagers",
                build_serialized_file("6000.0.60f1", {
                                                         {1, 141, encode_build_settings()},
                                                         {2, 78, encode_tag_manager()},
                                                     }));
    write_bytes(data_dir / "level0",
                build_serialized_file(
                    "6000.0.60f1",
                    {
                        // Active enabled SortingGroup with custom layer, order, sortAtRoot=true
                        {10, 1, encode_game_object("GroupEnabled", {11, 12}, true)},
                        {11, 4, encode_transform(10)},
                        {12, 210, encode_sorting_group(10, true, 200, 1, -42, true, true)},
                        // Disabled SortingGroup with positive order, sortAtRoot=false
                        {20, 1, encode_game_object("GroupDisabled", {21, 22}, true)},
                        {21, 4, encode_transform(20)},
                        {22, 210, encode_sorting_group(20, false, 300, 2, 77, true, false)},
                    }));
    write_bytes(data_dir / "level1",
                build_serialized_file(
                    "2021.3.45f1",
                    {
                        // Explicit m_SortingLayerID=300 (Foreground), order=15
                        {30, 1, encode_game_object("U2020Explicit", {31, 32}, true)},
                        {31, 4, encode_transform(30)},
                        {32, 210, encode_sorting_group(30, true, 300, 2, 15, false, false)},
                        // Fallback: m_SortingLayerID=0, m_SortingLayer=-1 -> Background (uniqueID 100, order 0 = default(1) - 1)
                        {40, 1, encode_game_object("U2020Fallback", {41, 42}, true)},
                        {41, 4, encode_transform(40)},
                        {42, 210, encode_sorting_group(40, true, 0, -1, 3, false, false)},
                    }));

    expect(assets::open(data_dir.string(), schema_dir.string()), "open synthetic AssetDatabase (U6 + U2020 schemas)");

    // Part A: Unity 6 schema (with m_SortAtRoot)
    {
        auto* level = assets::db().file("level0");
        expect(level != nullptr, "level0 (Unity 6) file opened");
        if (level) {
            auto* go1 = fast_object_cast<GameObject>(assets::load(assets::db().find(level, 10)));
            auto* sg1 = fast_object_cast<SortingGroup>(assets::load(assets::db().find(level, 12)));
            auto* go2 = fast_object_cast<GameObject>(assets::load(assets::db().find(level, 20)));
            auto* sg2 = fast_object_cast<SortingGroup>(assets::load(assets::db().find(level, 22)));
            expect(go1 != nullptr && sg1 != nullptr, "Unity 6 enabled SortingGroup loaded as ClassID::SortingGroup");
            expect(go2 != nullptr && sg2 != nullptr, "Unity 6 disabled SortingGroup loaded as ClassID::SortingGroup");
            if (sg1 && sg2) {
                const intptr_t p1 = reinterpret_cast<intptr_t>(sg1);
                const intptr_t p2 = reinterpret_cast<intptr_t>(sg2);
                expect(sg1->enabled == true && beh_get_enabled(p1) && beh_get_active(p1),
                       "Unity 6 deserialized m_Enabled=1 sets Behaviour.enabled and isActiveAndEnabled");
                expect_eq(sg_get_layer(p1), 200, "Unity 6 deserialized m_SortingLayerID read by icall");
                expect_eq(sg_get_order(p1), -42, "Unity 6 deserialized negative m_SortingOrder read by icall");
                expect_eq(sg_get_gorder(p1), -42, "Unity 6 deserialized sortingGroupOrder read by icall");
                expect(sg_get_root(p1) == true, "Unity 6 deserialized m_SortAtRoot=true read by icall");
                expect(sg_get_idx(p1) >= 0 && sg_get_gid(p1) == sg_get_idx(p1) + 1,
                       "Unity 6 deserialized SortingGroup gets valid index & sortingGroupID");
                Il2CppObject* w1 = make_wrapper(sg1);
                expect(resolve_handle(sg_by_idx(sg_get_idx(p1))) == w1,
                       "GetSortingGroupByIndex resolves deserialized SortingGroup");

                expect(sg2->enabled == false && !beh_get_enabled(p2) && !beh_get_active(p2),
                       "Unity 6 deserialized m_Enabled=0 disables SortingGroup");
                expect_eq(sg_get_layer(p2), 300, "Unity 6 disabled SortingGroup keeps m_SortingLayerID");
                expect_eq(sg_get_order(p2), 77, "Unity 6 disabled SortingGroup keeps m_SortingOrder");
                expect(sg_get_root(p2) == false, "Unity 6 disabled SortingGroup keeps m_SortAtRoot=false");

                // Child Renderer attached under sg1 sees sg1's ID and key; under disabled sg2 sees invalid ID (0).
                SpriteRenderer sr1, sr2;
                sr1.sorting_order = 9;
                sr2.sorting_order = 12;
                go1->add_component(&sr1);
                go2->add_component(&sr2);
                expect_eq(rend_sg_id(reinterpret_cast<intptr_t>(&sr1)), sg_get_gid(p1),
                          "Renderer under deserialized enabled SortingGroup gets its sortingGroupID");
                expect_eq(rend_sg_order(reinterpret_cast<intptr_t>(&sr1)), 9,
                          "Renderer under deserialized enabled SortingGroup reports its sortingOrder");
                expect(rend_sg_key(reinterpret_cast<intptr_t>(&sr1)) != 0u,
                       "Renderer under deserialized enabled SortingGroup gets non-zero sortingGroupKey");
                expect_eq(rend_sg_id(reinterpret_cast<intptr_t>(&sr2)), 0,
                          "Renderer under deserialized disabled SortingGroup gets invalidSortingGroupID (0)");

                // Enabling sg2 via Behaviour.set_enabled immediately activates grouping for sr2.
                beh_set_enabled(p2, true);
                expect_eq(rend_sg_id(reinterpret_cast<intptr_t>(&sr2)), sg_get_gid(p2),
                          "Enabling SortingGroup via Behaviour.set_enabled activates child Renderer sortingGroupID");

                // Cloning via player::instantiate preserves all SortingGroup fields.
                auto* clone_go = fast_object_cast<GameObject>(player::instantiate(go1, nullptr, false, nullptr, nullptr));
                expect(clone_go != nullptr, "player::instantiate clones GameObject with SortingGroup");
                SortingGroup* clone_sg = nullptr;
                if (clone_go) {
                    for (Component* c : clone_go->components)
                        if (c && c->class_id == ClassID::SortingGroup) clone_sg = static_cast<SortingGroup*>(c);
                }
                expect(clone_sg != nullptr && clone_sg != sg1 && clone_sg->enabled == sg1->enabled &&
                           clone_sg->sorting_layer_id == 200 && clone_sg->sorting_order == -42 &&
                           clone_sg->sort_at_root == true,
                       "Instantiate clones SortingGroup enabled, sortingLayerID, sortingOrder, sortAtRoot");
                if (clone_go) player::destroy_immediate(clone_go);
            }
            if (go1) player::destroy_immediate(go1);
            if (go2) player::destroy_immediate(go2);
            flush_graveyard();
        }
    }

    // Part B: Unity 2020/2021 schema (no m_SortAtRoot, plus m_SortingLayer fallback when m_SortingLayerID == 0)
    {
        auto* level = assets::db().file("level1");
        expect(level != nullptr, "level1 (Unity 2020/2021) file opened");
        if (level) {
            auto* go3 = fast_object_cast<GameObject>(assets::load(assets::db().find(level, 30)));
            auto* sg3 = fast_object_cast<SortingGroup>(assets::load(assets::db().find(level, 32)));
            auto* go4 = fast_object_cast<GameObject>(assets::load(assets::db().find(level, 40)));
            auto* sg4 = fast_object_cast<SortingGroup>(assets::load(assets::db().find(level, 42)));
            expect(sg3 != nullptr && sg3->enabled && sg3->sorting_layer_id == 300 && sg3->sorting_order == 15 &&
                       !sg3->sort_at_root,
                   "Unity 2020 SortingGroup deserializes enabled, layerID, order, and defaults sortAtRoot=false");
            expect(sg4 != nullptr && sg4->enabled && sg4->sorting_layer_id == 100 && sg4->sorting_order == 3,
                   "Unity 2020 SortingGroup resolves m_SortingLayer=-1 fallback to Background uniqueID 100");
            if (go3) player::destroy_immediate(go3);
            if (go4) player::destroy_immediate(go4);
            flush_graveyard();
        }
    }

    fs::remove_all(root, ec);
}

void test_grouped_comparator_strict_weak_ordering() {
    // Build a 3-level nested SortingGroup tree + root sibling + detached sortAtRoot group:
    //   g0 (root, sl=0, order=1, dist=5, tie=100)
    //     g1 (child of g0, sl=0, order=2, dist=5, tie=101)
    //       g2 (child of g1, sl=0, order=1, dist=5, tie=102)
    //     g3 (child of g0, sl=0, order=2, dist=3, tie=103)  // ties g1 on sl/order, closer (dist=3 < 5 -> draws after g1)
    //   g4 (root, sl=0, order=1, dist=5, tie=104)            // ties g0 on sl/order/dist, tie 104 > 100 -> draws after g0
    //   g5 (detached sortAtRoot, sl=0, order=0, dist=5, tie=105)
    std::vector<detail::SortGroupNode> groups(6);
    groups[0] = {-1, 0, 0, 0, 1, 5.0f, 100};
    groups[1] = {0, 0, 1, 0, 2, 5.0f, 101};
    groups[2] = {1, 0, 2, 0, 1, 5.0f, 102};
    groups[3] = {0, 0, 1, 0, 2, 3.0f, 103};
    groups[4] = {-1, 4, 0, 0, 1, 5.0f, 104};
    groups[5] = {-1, 5, 0, 0, 0, 5.0f, 105};

    // Mix of opaque, ungrouped transparent, direct children, nested children, and ties.
    std::vector<detail::FullSortItem> items = {
        {0, 0, 0, 2000, 0, 0, 0, 5.0f, 1, -1, false},     // opaque -> always first
        {1, 0, 50, 3000, 0, 0, 0, 5.0f, 2, 5, true},      // in g5 (root order 0)
        {2, 0, 1, 3000, 0, 0, 0, 5.0f, 3, -1, true},      // ungrouped (order 1, tie 3 < g0.tie 100 -> before g0)
        {3, 0, 0, 3000, 0, 0, 0, 5.0f, 4, 0, true},       // direct in g0 (order 0 < g1 order 2)
        {4, 0, 10, 3000, 0, 0, 0, 5.0f, 5, 1, true},      // direct in g1 (order 10 > g2 order 1)
        {5, 0, 99, 3000, 0, 0, 0, 5.0f, 6, 2, true},      // in g2 inside g1 (g2 order 1 < item 4 order 10)
        {6, 0, -5, 3000, 0, 0, 0, 5.0f, 7, 3, true},      // in g3 (g3 draws after g1)
        {7, 0, 100, 3000, 0, 0, 0, 5.0f, 8, 0, true},     // direct in g0 (order 100 > g1/g3 order 2)
        {8, 0, -100, 3000, 0, 0, 0, 5.0f, 9, 4, true},    // in g4 (draws after all of g0)
        {9, 0, 2, 3000, 0, 0, 0, 5.0f, 10, -1, true},     // ungrouped (order 2 > g4 order 1)
        {10, 0, 1, 3000, 0, 0, 0, 5.0f, 100, -1, true},   // synthetic identical tie as g0 (group precedes leaf!)
    };

    auto cmp = [&](const detail::FullSortItem& a, const detail::FullSortItem& b) {
        return detail::full_sort_item_less_grouped(a, b, groups);
    };

    // Exhaustive strict-weak-ordering verification over all pairs and triples.
    bool irreflexive = true;
    bool asymmetric = true;
    bool transitive = true;
    const size_t n = items.size();
    for (size_t i = 0; i < n; ++i) {
        if (cmp(items[i], items[i])) irreflexive = false;
        for (size_t j = 0; j < n; ++j) {
            if (cmp(items[i], items[j]) && cmp(items[j], items[i])) asymmetric = false;
            for (size_t k = 0; k < n; ++k) {
                if (cmp(items[i], items[j]) && cmp(items[j], items[k]) && !cmp(items[i], items[k])) transitive = false;
            }
        }
    }
    expect(irreflexive, "full_sort_item_less_grouped is irreflexive");
    expect(asymmetric, "full_sort_item_less_grouped is asymmetric");
    expect(transitive, "full_sort_item_less_grouped is transitive across all triples");

    // Verify exact expected sorted order:
    // 0 (opaque) -> 1 (g5:0) -> 2 (root:1,tie=3) -> [g0:1,tie=100: 3 (g0:0), [g1:2,dist=5: 5 (g2:1), 4 (g1:10)],
    // 6 (g3:2,dist=3), 7 (g0:100)] -> 10 (root:1,tie=100,leaf>group) -> 8 (g4:1,tie=104) -> 9 (root:2)
    std::vector<detail::FullSortItem> sorted = items;
    std::reverse(sorted.begin(), sorted.end());
    std::sort(sorted.begin(), sorted.end(), cmp);
    const std::vector<uint32_t> want = {0, 1, 2, 3, 5, 4, 6, 7, 10, 8, 9};
    bool order_ok = (sorted.size() == want.size());
    for (size_t i = 0; i < want.size() && order_ok; ++i) {
        if (sorted[i].idx != want[i]) order_ok = false;
    }
    expect(order_ok, "full_sort_item_less_grouped produces exact atomic nested SortingGroup draw order");
}

}  // namespace

RADICAL_TEST_MAIN() {
    setup_fake_il2cpp();
    test_deserialization_and_icalls();
    test_grouped_comparator_strict_weak_ordering();
    return radical::test::summary("sorting_group");
}
