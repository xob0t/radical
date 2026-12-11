// Regression test for #289: a Texture2D embedded inside a level* scene file must still load its
// pixels lazily (via read_rgba8() / load_source() / gpu()) AFTER load_scene() releases the level
// file's object table, without dereferencing a dangling ObjectInfo* and without leaking the table
// back permanently. Also verifies Mesh::source() stores a stable ObjectRef across table release.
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
#include "render/objects.h"
#include "serialize/asset_db.h"
#include "test_assert.h"

namespace fs = std::filesystem;
using namespace radical;
using namespace radical::serialize;

namespace {

int g_passed = 0, g_failed = 0;

void expect(bool ok, const char* what) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        std::printf("FAILED: %s\n", what);
    }
}

void push_be32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(uint8_t(x >> 24));
    v.push_back(uint8_t(x >> 16));
    v.push_back(uint8_t(x >> 8));
    v.push_back(uint8_t(x));
}

void push_le16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(uint8_t(x));
    v.push_back(uint8_t(x >> 8));
}

void push_le32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(uint8_t(x));
    v.push_back(uint8_t(x >> 8));
    v.push_back(uint8_t(x >> 16));
    v.push_back(uint8_t(x >> 24));
}

void push_le64(std::vector<uint8_t>& v, uint64_t x) {
    push_le32(v, uint32_t(x));
    push_le32(v, uint32_t(x >> 32));
}

void push_rtts_str(std::vector<uint8_t>& v, const std::string& s) {
    push_le32(v, uint32_t(s.size()));
    v.insert(v.end(), s.begin(), s.end());
}

void push_unity_str(std::vector<uint8_t>& v, const std::string& s) {
    push_le32(v, uint32_t(s.size()));
    v.insert(v.end(), s.begin(), s.end());
    while (v.size() % 4) v.push_back(0);
}

struct NodeSpec {
    uint8_t level;
    const char* type;
    const char* name;
    int32_t byte_size;
    uint32_t meta_flag;
};

std::vector<uint8_t> build_schema() {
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

    const std::vector<NodeSpec> bs_nodes = {
        {0, "BuildSettings", "Base", -1, 0},
        {1, "vector", "scenes", -1, 0},
        {2, "Array", "Array", -1, 0},
        {3, "int", "size", 4, 0},
        {3, "string", "data", -1, 0},
        {4, "Array", "Array", -1, 0x4000},
        {5, "int", "size", 4, 0},
        {5, "char", "data", 1, 0},
    };

    const std::vector<NodeSpec> tex_nodes = {
        {0, "Texture2D", "Base", -1, 0},
        {1, "string", "m_Name", -1, 0x8000},
        {2, "Array", "Array", -1, 0x4001},
        {3, "int", "size", 4, 1},
        {3, "char", "data", 1, 1},
        {1, "int", "m_Width", 4, 0},
        {1, "int", "m_Height", 4, 0},
        {1, "unsigned int", "m_CompleteImageSize", 4, 0},
        {1, "int", "m_TextureFormat", 4, 0},
        {1, "int", "m_MipCount", 4, 0},
        {1, "bool", "m_IsReadable", 1, 0x4000},
        {1, "GLTextureSettings", "m_TextureSettings", -1, 0},
        {2, "int", "m_FilterMode", 4, 0},
        {2, "int", "m_Aniso", 4, 0},
        {2, "float", "m_MipBias", 4, 0},
        {2, "int", "m_WrapU", 4, 0},
        {2, "int", "m_WrapV", 4, 0},
        {1, "TypelessData", "image data", -1, 0x4000},
        {2, "int", "size", 4, 0},
        {2, "UInt8", "data", 1, 0},
        {1, "StreamingInfo", "m_StreamData", -1, 0},
        {2, "UInt64", "offset", 8, 0},
        {2, "unsigned int", "size", 4, 0},
        {2, "string", "path", -1, 0x8000},
        {3, "Array", "Array", -1, 0x4001},
        {4, "int", "size", 4, 1},
        {4, "char", "data", 1, 1},
    };

    struct ClassDef {
        int32_t id;
        const char* name;
        const std::vector<NodeSpec>* nodes;
    };
    const ClassDef classes[] = {
        {28, "Texture2D", &tex_nodes},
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
    push_rtts_str(out, "synthetic scene embedded texture schema");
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
    meta.push_back(0);  // enable_type_tree = false (uses schema)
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

    uint32_t rel_off = 0;
    std::vector<uint8_t> payload_blob;
    for (size_t i = 0; i < objs.size(); i++) {
        push_le64(meta, uint64_t(objs[i].path_id));
        push_le32(meta, rel_off);
        push_le32(meta, uint32_t(objs[i].payload.size()));
        push_le32(meta, uint32_t(i));
        payload_blob.insert(payload_blob.end(), objs[i].payload.begin(), objs[i].payload.end());
        rel_off += uint32_t(objs[i].payload.size());
    }
    push_le32(meta, 0);  // scripts
    push_le32(meta, 0);  // externals
    meta.push_back(0);   // user_info

    const uint32_t header_size = 20;
    const uint32_t data_offset = (header_size + uint32_t(meta.size()) + 15u) & ~15u;
    const uint32_t file_size = data_offset + uint32_t(payload_blob.size());

    std::vector<uint8_t> file;
    push_be32(file, uint32_t(meta.size()));
    push_be32(file, file_size);
    push_be32(file, 17);
    push_be32(file, data_offset);
    file.push_back(0);
    file.push_back(0);
    file.push_back(0);
    file.push_back(0);
    file.insert(file.end(), meta.begin(), meta.end());
    file.resize(data_offset, 0);
    file.insert(file.end(), payload_blob.begin(), payload_blob.end());
    return file;
}

std::vector<uint8_t> make_texture2d_payload(const std::string& name, int width, int height,
                                            const std::vector<uint8_t>& rgba32) {
    std::vector<uint8_t> b;
    push_unity_str(b, name);
    push_le32(b, uint32_t(width));
    push_le32(b, uint32_t(height));
    push_le32(b, uint32_t(rgba32.size()));
    push_le32(b, 4);  // TextureFormat::RGBA32
    push_le32(b, 1);  // mip_count
    b.push_back(1);   // m_IsReadable = true
    while (b.size() % 4) b.push_back(0);
    // m_TextureSettings: filter=0 (Point), aniso=1, mip_bias=0.0f, wrapU=1 (Clamp), wrapV=1 (Clamp)
    push_le32(b, 0);
    push_le32(b, 1);
    push_le32(b, 0);
    push_le32(b, 1);
    push_le32(b, 1);
    // image data (TypelessData)
    push_le32(b, uint32_t(rgba32.size()));
    b.insert(b.end(), rgba32.begin(), rgba32.end());
    while (b.size() % 4) b.push_back(0);
    // m_StreamData (empty)
    push_le64(b, 0);
    push_le32(b, 0);
    push_unity_str(b, "");
    return b;
}

void write_file(const fs::path& p, const std::vector<uint8_t>& bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
}

}  // namespace

int main() {
    radical::test::TempDir tmp("radical_scene_embedded_texture_test_");
    const fs::path root = tmp.path();
    const fs::path data_dir = root / "data";
    const fs::path schema_dir = root / "schemas";

    const std::vector<uint8_t> expected_pixels = {
        0x11, 0x22, 0x33, 0xFF,  // (0, 0)
        0x44, 0x55, 0x66, 0xEE,  // (1, 0)
        0x77, 0x88, 0x99, 0xDD,  // (0, 1)
        0xAA, 0xBB, 0xCC, 0xCC,  // (1, 1)
    };

    std::vector<uint8_t> bs_payload;
    push_le32(bs_payload, 1);
    push_unity_str(bs_payload, "Assets/Scene0.unity");

    write_file(schema_dir / "6000.3.23f1.bin", build_schema());
    write_file(data_dir / "globalgamemanagers", build_serialized_file({{1, 141, bs_payload}}));
    write_file(data_dir / "level0",
               build_serialized_file({{42, 28, make_texture2d_payload("EmbeddedTex", 2, 2, expected_pixels)}}));

    expect(assets::open(data_dir.string(), schema_dir.string()), "assets::open succeeds on synthetic scene");

    assets::LoadedScene scene;
    expect(assets::load_scene(0, scene), "assets::load_scene(0) succeeds");

    SerializedFile* lvl0 = assets::db().file("level0");
    expect(lvl0 != nullptr, "level0 file is registered in AssetDatabase");
    expect(lvl0 && lvl0->object_table_released() && lvl0->objects().empty(),
           "load_scene() releases level0 object table on exit");

    render::Texture2D* tex = nullptr;
    for (Object* o : scene.standalone_objects) {
        if (auto* t = dynamic_cast<render::Texture2D*>(o)) tex = t;
    }
    expect(tex != nullptr, "embedded Texture2D loaded from level0");
    if (tex) {
        expect(tex->name == "EmbeddedTex" && tex->width == 2 && tex->height == 2,
               "embedded Texture2D metadata decoded");
        expect(!tex->source_loaded, "embedded Texture2D pixels stay lazy after load_scene()");
        expect(tex->source.file == lvl0 && tex->source.path_id == 42,
               "embedded Texture2D stores stable (file, path_id) source ref");

        // Verify is_readable() does not dangle after release_object_table() and keeps table released.
        expect(tex->is_readable(), "is_readable() works after level0 object table release");
        expect(lvl0->object_table_released(), "is_readable() leaves level0 object table released");

        // Verify lazy pixel read (load_source() -> read_rgba8()) succeeds after table release and
        // re-releases the temporary object table reload on exit.
        std::vector<uint8_t> got;
        expect(tex->read_rgba8(0, 0, 2, 2, got), "read_rgba8() loads embedded Texture2D after table release");
        expect(tex->source_loaded, "source_loaded becomes true after read_rgba8()");
        expect(got == expected_pixels, "read_rgba8() returns exact serialized RGBA32 pixels");
        expect(lvl0->object_table_released(), "load_source() re-releases level0 object table on exit");
    }

    // Verify Mesh::set_source / Mesh::source keeps stable (file, path_id) across release_object_table().
    {
        auto* mesh = new render::Mesh();
        mesh->set_source(ObjectRef{lvl0, 42});
        expect(mesh->source().file == lvl0 && mesh->source().path_id == 42,
               "Mesh::source() retains stable (file, path_id) across release_object_table()");
    }

    // On Windows AssetDatabase keeps open handles to globalgamemanagers/level0 until process exit, so TempDir may
    // not remove the folder; its next use sweeps it.
    std::printf("scene_embedded_texture tests: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
