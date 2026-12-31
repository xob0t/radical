// Tests two-phase sequential scene loading in assets::load_scene():
// 1. A scene file whose objects have interleaved/reversed byte_start offsets vs path_id order loads
//    with every parent/child Transform, m_Component ordering, out.game_objects ordering (exact f->objects()
//    path_id order), active_in_hierarchy propagation (active root, inactive parent -> inactive child),
//    and component->game_object links intact.
// 2. Reloading the same scene (SceneLoadScope isolation) produces fresh distinct GameObjects & Transforms.
// 3. Loading a prefab/non-scene hierarchy outside load_scene() still wires parent/children & components eagerly.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "assets/assets.h"
#include "assets/scene.h"
#include "core/object.h"
#include "render/camera.h"
#include "render/lighting.h"
#include "serialize/asset_db.h"
#include "test_assert.h"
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

    const std::vector<NodeSpec> tf_nodes = {
        {0, "Transform", "Base", -1, 0},
        {1, "PPtr<GameObject>", "m_GameObject", 12, 0},
        {2, "int", "m_FileID", 4, 0},
        {2, "SInt64", "m_PathID", 8, 0},
        {1, "Quaternionf", "m_LocalRotation", 16, 0},
        {2, "float", "x", 4, 0}, {2, "float", "y", 4, 0}, {2, "float", "z", 4, 0}, {2, "float", "w", 4, 0},
        {1, "Vector3f", "m_LocalPosition", 12, 0},
        {2, "float", "x", 4, 0}, {2, "float", "y", 4, 0}, {2, "float", "z", 4, 0},
        {1, "Vector3f", "m_LocalScale", 12, 0},
        {2, "float", "x", 4, 0}, {2, "float", "y", 4, 0}, {2, "float", "z", 4, 0},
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

    const std::vector<NodeSpec> light_nodes = {
        {0, "Light", "Base", -1, 0},
        {1, "PPtr<GameObject>", "m_GameObject", 12, 0},
        {2, "int", "m_FileID", 4, 0},
        {2, "SInt64", "m_PathID", 8, 0},
        {1, "UInt8", "m_Enabled", 1, kAlign},
        {1, "int", "m_Type", 4, 0},
        {1, "ColorRGBA", "m_Color", 16, 0},
        {2, "float", "r", 4, 0}, {2, "float", "g", 4, 0}, {2, "float", "b", 4, 0}, {2, "float", "a", 4, 0},
        {1, "float", "m_Intensity", 4, 0},
        {1, "float", "m_Range", 4, 0},
    };

    const std::vector<NodeSpec> pd_nodes = {
        {0, "PlayableDirector", "Base", -1, 0},
        {1, "PPtr<GameObject>", "m_GameObject", 12, 0},
        {2, "int", "m_FileID", 4, 0},
        {2, "SInt64", "m_PathID", 8, 0},
        {1, "UInt8", "m_Enabled", 1, kAlign},
        {1, "PPtr<Object>", "m_PlayableAsset", 12, 0},
        {2, "int", "m_FileID", 4, 0},
        {2, "SInt64", "m_PathID", 8, 0},
        {1, "vector", "m_SceneBindings", -1, 0},
        {2, "Array", "Array", -1, 0},
        {3, "int", "size", 4, 0},
        {3, "GenericBinding", "data", 24, 0},
        {4, "PPtr<Object>", "key", 12, 0},
        {5, "int", "m_FileID", 4, 0},
        {5, "SInt64", "m_PathID", 8, 0},
        {4, "PPtr<Object>", "value", 12, 0},
        {5, "int", "m_FileID", 4, 0},
        {5, "SInt64", "m_PathID", 8, 0},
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
        {1, "GameObject", &go_nodes},
        {4, "Transform", &tf_nodes},
        {108, "Light", &light_nodes},
        {141, "BuildSettings", &bs_nodes},
        {320, "PlayableDirector", &pd_nodes},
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
    push_rtts_str(out, "synthetic sequential_scene_load schema");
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

// Writes objects into the data section in `data_order` (indices into `objs`), while keeping the
// object table in `objs` order so path_id order and byte_start order intentionally disagree.
std::vector<uint8_t> build_serialized_file_reordered(const std::vector<ObjSpec>& objs,
                                                     const std::vector<size_t>& data_order) {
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
    std::vector<uint64_t> offsets(objs.size(), 0);
    for (size_t idx : data_order) {
        while (data.size() % 8) data.push_back(0);
        offsets[idx] = data.size();
        data.insert(data.end(), objs[idx].payload.begin(), objs[idx].payload.end());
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

std::vector<uint8_t> make_go(const std::string& name, const std::vector<int64_t>& comps, bool active) {
    std::vector<uint8_t> p;
    push_le32(p, uint32_t(comps.size()));
    for (int64_t cid : comps) {
        push_le32(p, 0u);
        push_le64(p, uint64_t(cid));
    }
    push_le32(p, 0u);  // layer
    push_unity_str(p, name);
    push_le16(p, 0u);  // tag
    p.push_back(active ? 1 : 0);
    align4(p);
    return p;
}

std::vector<uint8_t> make_tf(int64_t go_id, Vector3 pos, int64_t father_id, const std::vector<int64_t>& children) {
    std::vector<uint8_t> p;
    push_le32(p, 0u);
    push_le64(p, uint64_t(go_id));
    push_f32(p, 0.0f); push_f32(p, 0.0f); push_f32(p, 0.0f); push_f32(p, 1.0f);
    push_f32(p, pos.x); push_f32(p, pos.y); push_f32(p, pos.z);
    push_f32(p, 1.0f); push_f32(p, 1.0f); push_f32(p, 1.0f);
    push_le32(p, uint32_t(children.size()));
    for (int64_t cid : children) {
        push_le32(p, 0u);
        push_le64(p, uint64_t(cid));
    }
    push_le32(p, 0u);
    push_le64(p, uint64_t(father_id));
    return p;
}

std::vector<uint8_t> make_light(int64_t go_id, float intensity) {
    std::vector<uint8_t> p;
    push_le32(p, 0u);
    push_le64(p, uint64_t(go_id));
    p.push_back(1);
    align4(p);
    push_le32(p, 2u);  // Point
    push_f32(p, 1.0f); push_f32(p, 1.0f); push_f32(p, 1.0f); push_f32(p, 1.0f);
    push_f32(p, intensity);
    push_f32(p, 10.0f);
    return p;
}

std::vector<uint8_t> make_playable_director(int64_t go_id, const std::vector<int64_t>& binding_values) {
    std::vector<uint8_t> p;
    push_le32(p, 0u);
    push_le64(p, uint64_t(go_id));
    p.push_back(1);
    align4(p);
    push_le32(p, 0u);
    push_le64(p, 0u);
    push_le32(p, uint32_t(binding_values.size()));
    for (int64_t vid : binding_values) {
        push_le32(p, 0u);
        push_le64(p, 0u);
        push_le32(p, 0u);
        push_le64(p, uint64_t(vid));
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
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const fs::path root = fs::temp_directory_path() / "radical_sequential_scene_load_test";
    std::error_code ec;
    fs::remove_all(root, ec);

    const fs::path data_dir = root / "data";
    const fs::path schema_dir = root / "schemas";
    write_bytes(schema_dir / "6000.3.23f1.bin", build_schema());

    std::vector<uint8_t> bs_payload;
    push_le32(bs_payload, 1u);
    push_unity_str(bs_payload, "Assets/SeqScene.unity");
    write_bytes(data_dir / "globalgamemanagers", build_serialized_file_reordered({{1, 141, bs_payload}}, {0}));

    // Hierarchy in level0:
    //   RootActive (path 10, active=true) -> Transform 100 -> children [101, 102], plus Light 200 & Light 201
    //   ChildA     (path 20, active=true) -> Transform 101 (father 100)
    //   ChildOff   (path 30, active=false) -> Transform 102 (father 100) -> child [103]
    //   GrandChild (path 40, active=true) -> Transform 103 (father 102) -> must inherit active_in_hierarchy == false
    // Data section byte_start order is intentionally scrambled (PlayableDirector first with 1-hop same-file
    // PPtr binding to GrandChild, then components, transforms, and GameObjects in reverse) to verify both
    // Pass 1 sequential read + Pass 1b deferred wiring AND that 1-hop same-file PPtr loads preserve each
    // GameObject's own f->objects() order_idx instead of inheriting the caller's current_order_idx.
    const std::vector<ObjSpec> objs = {
        {10, 1, make_go("RootActive", {100, 200, 201, 300}, true)},
        {20, 1, make_go("ChildA", {101}, true)},
        {30, 1, make_go("ChildOff", {102}, false)},
        {40, 1, make_go("GrandChild", {103}, true)},
        {100, 4, make_tf(10, {1, 2, 3}, 0, {101, 102})},
        {101, 4, make_tf(20, {4, 5, 6}, 100, {})},
        {102, 4, make_tf(30, {7, 8, 9}, 100, {103})},
        {103, 4, make_tf(40, {10, 11, 12}, 102, {})},
        {200, 108, make_light(10, 1.5f)},
        {201, 108, make_light(10, 3.5f)},
        {300, 320, make_playable_director(10, {40, 10})},
    };
    const std::vector<size_t> scrambled_data_order = {10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0};
    write_bytes(data_dir / "level0", build_serialized_file_reordered(objs, scrambled_data_order));

    // Also place a prefab hierarchy in sharedassets0.assets to verify non-scene eager loading still works.
    write_bytes(data_dir / "sharedassets0.assets", build_serialized_file_reordered(objs, scrambled_data_order));

    expect(assets::open(data_dir.string(), schema_dir.string()), "open synthetic AssetDatabase");

    // 1. Load scene 0 via two-phase sequential loader
    assets::LoadedScene s1;
    expect(assets::load_scene(0, s1), "1: load_scene(0) succeeds");
    expect(s1.game_objects.size() == 4, "1: 4 GameObjects loaded");
    if (s1.game_objects.size() == 4) {
        expect(s1.game_objects[0]->name == "RootActive" && s1.game_objects[1]->name == "ChildA" &&
                   s1.game_objects[2]->name == "ChildOff" && s1.game_objects[3]->name == "GrandChild",
               "1: out.game_objects preserves exact f->objects() path_id order despite reversed byte_start offsets");

        GameObject* root_go = s1.game_objects[0];
        GameObject* child_a = s1.game_objects[1];
        GameObject* child_off = s1.game_objects[2];
        GameObject* grand = s1.game_objects[3];

        expect(root_go->components.size() == 4, "1: RootActive has Transform + 2 Lights + PlayableDirector");
        if (root_go->components.size() == 4) {
            auto* l0 = fast_object_cast<render::Light>(root_go->components[1]);
            auto* l1 = fast_object_cast<render::Light>(root_go->components[2]);
            expect(l0 && l1 && l0->intensity == 1.5f && l1->intensity == 3.5f && l0->game_object == root_go &&
                       l1->game_object == root_go,
                   "1: m_Component order and component->game_object pointers match exactly");
        }

        Transform* rt = root_go->transform();
        Transform* at = child_a->transform();
        Transform* ot = child_off->transform();
        Transform* gt = grand->transform();
        expect(rt && at && ot && gt, "1: all GameObjects have Transforms");
        if (rt && at && ot && gt) {
            expect(rt->parent == nullptr && rt->children.size() == 2 && rt->children[0] == at && rt->children[1] == ot,
                   "1: root children wired in exact serialized order");
            expect(at->parent == rt && ot->parent == rt && gt->parent == ot && ot->children.size() == 1 &&
                       ot->children[0] == gt,
                   "1: nested parent/child links wired accurately");
        }

        expect(root_go->active_in_hierarchy() && child_a->active_in_hierarchy() && !child_off->active_in_hierarchy() &&
                   !grand->active_in_hierarchy(),
               "1: active_in_hierarchy propagated across deferred hierarchy");
    }

    // 2. Reload scene 0 to verify SceneLoadScope isolation creates distinct objects
    assets::LoadedScene s2;
    expect(assets::load_scene(0, s2) && s2.game_objects.size() == 4, "2: second load_scene(0) succeeds");
    if (s1.game_objects.size() == 4 && s2.game_objects.size() == 4) {
        expect(s1.game_objects[0] != s2.game_objects[0] &&
                   s1.game_objects[0]->transform() != s2.game_objects[0]->transform(),
               "2: reloading scene creates distinct GameObjects and Transforms");
    }

    // 3. Non-scene file (sharedassets0.assets) still loads eagerly with intact hierarchy
    SerializedFile* shared0 = assets::db().file("sharedassets0.assets");
    expect(shared0 != nullptr, "3: sharedassets0.assets opened");
    if (shared0) {
        auto* prefab_root = fast_object_cast<GameObject>(assets::load(assets::db().find(shared0, 10)));
        expect(prefab_root && prefab_root->name == "RootActive" && prefab_root->components.size() == 4 &&
                   prefab_root->transform() && prefab_root->transform()->children.size() == 2 &&
                   prefab_root->active_in_hierarchy(),
               "3: non-scene prefab hierarchy loads eagerly with full links and active state");
        if (prefab_root && prefab_root->transform() && prefab_root->transform()->children.size() == 2) {
            Transform* ot = prefab_root->transform()->children[1];
            expect(ot && ot->children.size() == 1 && ot->children[0]->game_object &&
                       !ot->children[0]->game_object->active_in_hierarchy(),
                   "3: non-scene prefab inactive propagation works");
        }
    }

    for (GameObject* go : s1.game_objects) retire_object(go);
    for (GameObject* go : s2.game_objects) retire_object(go);
    flush_graveyard();
    fs::remove_all(root, ec);

    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
