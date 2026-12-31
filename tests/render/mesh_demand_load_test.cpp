// Serialized demand-load tests for Mesh (header-only load, auto-drop, late reload, packed IB stability):
// 1. Real serialized demand-load via MeshLoader/kMeshHeaderTable: is_source_loaded() stays false across metadata &
//    static_batch_bounds(); first geometry() materializes + auto-drops !readable >300-vert mesh; late ensure_cpu_data()
//    reloads CPU blobs with stable revision() and suppresses reload/drop thrashing on subsequent draws.
// 2. Demand loading after AssetDatabase::release_object_table() (scene-embedded mesh).
// 3. Multi-submesh packed_ib survives Mesh::changed() (mesh.bounds = ... / MarkModified) and set_submesh_count()
//    is rejected on !readable meshes (regression for packed_ib destruction on bounds edit).
// 4. Mesh::rigid_single_bone_index() materializes an unloaded demand-loaded skinned mesh and returns the bone index.
// 5. CanvasRenderer::set_mesh() and bake_skinned_mesh() reload auto-dropped !readable >300-vert meshes;
//    positions_collapsed() stays accurate across auto-drop; ensure_cpu_data() returns false on runtime/explicitly
//    UploadMeshData(true)-dropped meshes and true on auto-dropped serialized meshes.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "assets/assets.h"
#include "core/object.h"
#include "gfx/device.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/skinning.h"
#include "render/sprite.h"
#include "render/ui.h"
#include "serialize/asset_db.h"
#include "serialize/deferred_source.h"
#include "test_assert.h"
#include "test_env.h"
#include "test_runner.h"

namespace fs = std::filesystem;
using namespace radical;
using namespace radical::render;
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

struct MockBuffer final : public gfx::Buffer {
    std::vector<uint8_t> data;
    MockBuffer(gfx::BufferKind k, size_t sz, const void* init) {
        kind = k;
        size = sz;
        data.resize(sz, 0);
        if (init && sz) std::memcpy(data.data(), init, sz);
    }
};

class MockDevice final : public gfx::Device {
public:
    int max_texture_side() const override { return 1024; }
    bool texture_supported(const gfx::TextureDesc&) const override { return true; }
    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc&, const void*, size_t) override {
        return nullptr;
    }
    void update_texture(gfx::Texture*, int, const void*, size_t) override {}
    void generate_mips(gfx::Texture*) override {}
    std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind k, size_t sz, const void* data,
                                               gfx::BufferUsage) override {
        return std::make_unique<MockBuffer>(k, sz, data);
    }
    bool update_buffer(gfx::Buffer* b, const void* data, size_t sz) override {
        auto* mb = static_cast<MockBuffer*>(b);
        if (!mb || sz > mb->data.size()) return false;
        if (data && sz) std::memcpy(mb->data.data(), data, sz);
        return true;
    }
    bool write_buffer(gfx::Buffer* b, size_t off, const void* data, size_t sz) override {
        auto* mb = static_cast<MockBuffer*>(b);
        if (!mb || off + sz > mb->data.size()) return false;
        if (data && sz) std::memcpy(mb->data.data() + off, data, sz);
        return true;
    }
    uint64_t insert_fence() override { return 1; }
    bool fence_done(uint64_t) override { return true; }
    std::unique_ptr<gfx::Program> create_program(gfx::Stage, const void*, size_t,
                                                 const gfx::ProgramLayout*) override {
        return nullptr;
    }
    void set_render_target(gfx::Texture*, gfx::Texture*) override {}
    void target_size(int& w, int& h) const override { w = 64; h = 64; }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void set_constants(gfx::Stage, int, const void*, size_t) override {}
    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void draw(const gfx::DrawCall&) override {}
    void backbuffer_size(int& w, int& h) const override { w = 64; h = 64; }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
};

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

    const std::vector<NodeSpec> mesh_nodes = {
        {0, "Mesh", "Base", -1, 0},
        {1, "string", "m_Name", -1, 0},
        {2, "Array", "Array", -1, kAlign},
        {3, "int", "size", 4, 0},
        {3, "char", "data", 1, 0},
        {1, "vector", "m_SubMeshes", -1, 0},
        {2, "Array", "Array", -1, 0},
        {3, "int", "size", 4, 0},
        {3, "SubMesh", "data", 48, 0},
        {4, "unsigned int", "firstByte", 4, 0},
        {4, "unsigned int", "indexCount", 4, 0},
        {4, "int", "topology", 4, 0},
        {4, "unsigned int", "baseVertex", 4, 0},
        {4, "unsigned int", "firstVertex", 4, 0},
        {4, "unsigned int", "vertexCount", 4, 0},
        {4, "AABB", "localAABB", 24, 0},
        {5, "Vector3f", "m_Center", 12, 0},
        {6, "float", "x", 4, 0},
        {6, "float", "y", 4, 0},
        {6, "float", "z", 4, 0},
        {5, "Vector3f", "m_Extent", 12, 0},
        {6, "float", "x", 4, 0},
        {6, "float", "y", 4, 0},
        {6, "float", "z", 4, 0},
        {1, "vector", "m_BindPose", -1, 0},
        {2, "Array", "Array", -1, 0},
        {3, "int", "size", 4, 0},
        {3, "Matrix4x4f", "data", 64, 0},
        {4, "float", "e00", 4, 0}, {4, "float", "e01", 4, 0}, {4, "float", "e02", 4, 0}, {4, "float", "e03", 4, 0},
        {4, "float", "e10", 4, 0}, {4, "float", "e11", 4, 0}, {4, "float", "e12", 4, 0}, {4, "float", "e13", 4, 0},
        {4, "float", "e20", 4, 0}, {4, "float", "e21", 4, 0}, {4, "float", "e22", 4, 0}, {4, "float", "e23", 4, 0},
        {4, "float", "e30", 4, 0}, {4, "float", "e31", 4, 0}, {4, "float", "e32", 4, 0}, {4, "float", "e33", 4, 0},
        {1, "UInt8", "m_MeshCompression", 1, 0},
        {1, "bool", "m_IsReadable", 1, kAlign},
        {1, "int", "m_IndexFormat", 4, 0},
        {1, "vector", "m_IndexBuffer", -1, 0},
        {2, "Array", "Array", -1, kAlign},
        {3, "int", "size", 4, 0},
        {3, "UInt8", "data", 1, 0},
        {1, "VertexData", "m_VertexData", -1, 0},
        {2, "unsigned int", "m_VertexCount", 4, 0},
        {2, "vector", "m_Channels", -1, 0},
        {3, "Array", "Array", -1, 0},
        {4, "int", "size", 4, 0},
        {4, "ChannelInfo", "data", 4, 0},
        {5, "UInt8", "stream", 1, 0},
        {5, "UInt8", "offset", 1, 0},
        {5, "UInt8", "format", 1, 0},
        {5, "UInt8", "dimension", 1, 0},
        {2, "TypelessData", "m_DataSize", -1, kAlign},
        {3, "int", "size", 4, 0},
        {3, "UInt8", "data", 1, 0},
        {1, "AABB", "m_LocalAABB", 24, 0},
        {2, "Vector3f", "m_Center", 12, 0},
        {3, "float", "x", 4, 0},
        {3, "float", "y", 4, 0},
        {3, "float", "z", 4, 0},
        {2, "Vector3f", "m_Extent", 12, 0},
        {3, "float", "x", 4, 0},
        {3, "float", "y", 4, 0},
        {3, "float", "z", 4, 0},
        {1, "StreamingInfo", "m_StreamData", -1, 0},
        {2, "UInt64", "offset", 8, 0},
        {2, "unsigned int", "size", 4, 0},
        {2, "string", "path", -1, 0},
        {3, "Array", "Array", -1, kAlign},
        {4, "int", "size", 4, 0},
        {4, "char", "data", 1, 0},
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
        {43, "Mesh", &mesh_nodes},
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
    push_rtts_str(out, "synthetic mesh_demand_load schema");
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

struct MeshSpec {
    std::string name;
    int nv = 320;
    int submeshes = 3;
    bool readable = false;
    bool collapsed = false;
    int rigid_bone = -1;  // >= 0 adds 4 bind poses + blend weights/indices pointing exclusively to this bone
};

std::vector<uint8_t> make_mesh_payload(const MeshSpec& spec) {
    std::vector<uint8_t> p;
    push_unity_str(p, spec.name);

    // m_SubMeshes: 3 indices (6 bytes) per submesh, distinct localAABB per submesh.
    push_le32(p, uint32_t(spec.submeshes));
    for (int s = 0; s < spec.submeshes; ++s) {
        push_le32(p, uint32_t(s * 6));  // firstByte
        push_le32(p, 3u);               // indexCount
        push_le32(p, 0u);               // topology = Triangles
        push_le32(p, 0u);               // baseVertex
        push_le32(p, 0u);               // firstVertex
        push_le32(p, uint32_t(spec.nv));
        // localAABB: center = (10*(s+1), 2, 3), extent = (1, 2, 3)
        push_f32(p, float(10 * (s + 1)));
        push_f32(p, 2.0f);
        push_f32(p, 3.0f);
        push_f32(p, 1.0f);
        push_f32(p, 2.0f);
        push_f32(p, 3.0f);
    }

    // m_BindPose
    if (spec.rigid_bone >= 0) {
        push_le32(p, 4u);
        for (int b = 0; b < 4; ++b) {
            const Matrix4 id = Matrix4::identity();
            for (int row = 0; row < 4; ++row)
                for (int col = 0; col < 4; ++col) push_f32(p, id.m[col * 4 + row]);
        }
    } else {
        push_le32(p, 0u);
    }

    // m_MeshCompression (0) + m_IsReadable
    p.push_back(0);
    p.push_back(spec.readable ? 1 : 0);
    align4(p);

    // m_IndexFormat = 0 (UInt16)
    push_le32(p, 0u);

    // m_IndexBuffer
    const size_t idx_bytes = size_t(spec.submeshes) * 6u;
    push_le32(p, uint32_t(idx_bytes));
    for (int s = 0; s < spec.submeshes; ++s) {
        push_le16(p, uint16_t((s * 3) % spec.nv));
        push_le16(p, uint16_t((s * 3 + 1) % spec.nv));
        push_le16(p, uint16_t((s * 3 + 2) % spec.nv));
    }
    align4(p);

    // m_VertexData
    push_le32(p, uint32_t(spec.nv));
    // 14 ChannelInfo entries
    push_le32(p, 14u);
    for (int ch = 0; ch < 14; ++ch) {
        if (ch == 0) {
            p.push_back(0);  // stream 0
            p.push_back(0);  // offset 0
            p.push_back(uint8_t(gfx::AttribFormat::Float32));
            p.push_back(3);  // dim 3
        } else if (spec.rigid_bone >= 0 && ch == 12) {
            p.push_back(1);  // stream 1
            p.push_back(0);  // offset 0
            p.push_back(uint8_t(gfx::AttribFormat::Float32));
            p.push_back(4);  // 4 weights
        } else if (spec.rigid_bone >= 0 && ch == 13) {
            p.push_back(1);   // stream 1
            p.push_back(16);  // offset 16
            p.push_back(uint8_t(gfx::AttribFormat::UInt32));
            p.push_back(4);  // 4 bone indices
        } else {
            p.push_back(0);
            p.push_back(0);
            p.push_back(0);
            p.push_back(0);
        }
    }

    // Vertex data stream 0 (positions: nv * 12 bytes, 16-byte padded if stream 1 follows) + optional stream 1 (nv * 32)
    std::vector<uint8_t> vdata;
    for (int i = 0; i < spec.nv; ++i) {
        if (spec.collapsed) {
            push_f32(vdata, 7.0f);
            push_f32(vdata, 8.0f);
            push_f32(vdata, 9.0f);
        } else {
            push_f32(vdata, float(i));
            push_f32(vdata, float(i * 2));
            push_f32(vdata, -float(i));
        }
    }
    if (spec.rigid_bone >= 0) {
        while (vdata.size() % 16) vdata.push_back(0);
        for (int i = 0; i < spec.nv; ++i) {
            push_f32(vdata, 1.0f);
            push_f32(vdata, 0.0f);
            push_f32(vdata, 0.0f);
            push_f32(vdata, 0.0f);
            push_le32(vdata, uint32_t(spec.rigid_bone));
            push_le32(vdata, 0u);
            push_le32(vdata, 0u);
            push_le32(vdata, 0u);
        }
    }
    push_le32(p, uint32_t(vdata.size()));
    p.insert(p.end(), vdata.begin(), vdata.end());
    align4(p);

    // m_LocalAABB
    push_f32(p, 15.0f);
    push_f32(p, 2.0f);
    push_f32(p, 3.0f);
    push_f32(p, 10.0f);
    push_f32(p, 2.0f);
    push_f32(p, 3.0f);

    // m_StreamData (empty)
    push_le64(p, 0u);
    push_le32(p, 0u);
    push_unity_str(p, "");
    return p;
}

// A release + restore cycle also leaves the table dropped, so count the actual metadata reads.
struct CountingFile : MemoryFile {
    using MemoryFile::MemoryFile;
    uint64_t data_start = 0;
    int metadata_reads = 0;
    bool read(uint64_t offset, void* dst, size_t len) override {
        if (offset < data_start) ++metadata_reads;
        return MemoryFile::read(offset, dst, len);
    }
};

void test_released_mesh_sources() {
    auto bytes = build_serialized_file({
        {9, 43, std::vector<uint8_t>(128 * 1024)},  // keep block read-ahead away from metadata
        {10, 43, make_mesh_payload({"First", 320, 1})},
        {2, 43, make_mesh_payload({"Replacement", 321, 1})},
        {3, 43, make_mesh_payload({"Shadowed", 322, 1})},
        {3, 43, make_mesh_payload({"Canonical", 323, 1})},
        {4, 43, make_mesh_payload({"Large", 90000, 1})},
    });
    auto& db = assets::db();
    auto input = std::make_unique<CountingFile>(std::move(bytes));
    auto* stats = input.get();
    auto file = SerializedFile::open(std::move(input), "level0", &db.schemas());
    expect(bool(file), "open synthetic scene for deferred mesh reads");
    if (!file) return;
    stats->data_start = file->data_offset();

    std::unique_ptr<Mesh> first, replaced, large;
    {
        assets::SceneLoadScope scene(file.get());
        auto load = [&](int id) { return dynamic_cast<Mesh*>(assets::load(db.find(file.get(), id))); };
        first.reset(load(10));
        replaced.reset(load(2));
        large.reset(load(4));
    }
    expect(first && replaced && large, "scene mesh factories succeeded");
    if (!first || !replaced || !large) return;
    replaced->set_source({file.get(), 3});

    DeferredSourceInfo saved, shadowed, detached, other_file;
    other_file.remember(db.find(db.file("level0"), 10));
    saved.remember(db.find(file.get(), 10));
    shadowed.remember({file.get(), &file->objects()[3]});
    const ObjectInfo copy = *file->find(10);
    detached.remember(db.find(file.get(), 10));
    detached.remember({file.get(), &copy});
    {
        ScopedSourceRead read(db, {file.get(), 10}, saved);
        expect(read.handle.info == file->find(10), "a resident table takes precedence over a saved row");
    }
    expect(!file->object_table_released(), "a borrowed resident table stays live");
    db.release_object_table(file.get());
    stats->metadata_reads = 0;

    gfx::DrawCall dc{};
    gfx::VertexAttrib attribs[Mesh::kChannels]{};
    const uint64_t rev = first->revision();
    expect(first->geometry(0, dc, attribs) && !first->has_cpu_data() && first->vertex_count() == 320,
           "first scene draw auto-drops CPU geometry");
    expect(first->ensure_cpu_data() && first->has_cpu_data() && first->revision() == rev &&
               first->geometry(0, dc, attribs) && file->object_table_released() && stats->metadata_reads == 0,
           "first draw, CPU reload and redraw preserve revision and avoid all metadata reads");
    expect(replaced->ensure_cpu_data() && replaced->vertex_count() == 323 && file->object_table_released() &&
               stats->metadata_reads == 1,
           "replacement path resolves to the canonical duplicate and releases the index");
    expect(large->ensure_cpu_data() && large->vertex_count() == 90000 && file->object_table_released() &&
               stats->metadata_reads == 2,
           "overflow size resolves via the original side table and releases it again");

    auto fallback = [&](int id, const DeferredSourceInfo& row) {
        const int reads = stats->metadata_reads;
        bool canonical;
        {
            ScopedSourceRead read(db, {file.get(), id}, row);
            canonical = read.handle && read.handle.info == file->find(id);
        }
        return canonical && file->object_table_released() && stats->metadata_reads == reads + 1;
    };
    expect(fallback(3, shadowed), "noncanonical duplicate row cannot override the file lookup");
    expect(fallback(10, detached), "detached row invalidates a previous saved source");
    expect(fallback(10, other_file), "a different file can have the same name and path ID");
    expect(fallback(2, saved), "saved row cannot be used for a different path");
}

void write_bytes(const fs::path& p, const std::vector<uint8_t>& bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
}

}  // namespace

RADICAL_TEST_MAIN() {
    test::set_env("RADICAL_MESH_PRELOAD", "0");
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const fs::path root = fs::temp_directory_path() / "radical_mesh_demand_load_test";
    std::error_code ec;
    fs::remove_all(root, ec);

    const fs::path data_dir = root / "data";
    const fs::path schema_dir = root / "schemas";
    write_bytes(schema_dir / "6000.3.23f1.bin", build_schema());

    std::vector<uint8_t> bs_payload;
    push_le32(bs_payload, 1u);
    push_unity_str(bs_payload, "Assets/MeshTest.unity");
    write_bytes(data_dir / "globalgamemanagers", build_serialized_file({{1, 141, bs_payload}}));

    const std::vector<ObjSpec> level0_objs = {
        {10, 43, make_mesh_payload({"StaticMulti", 320, 3, false, false, -1})},
        {11, 43, make_mesh_payload({"SceneEmbedded", 320, 2, false, false, -1})},
        {12, 43, make_mesh_payload({"RigidSkinned", 320, 1, false, false, 2})},
        {13, 43, make_mesh_payload({"CollapsedMesh", 320, 1, false, true, -1})},
        {14, 43, make_mesh_payload({"UiMesh", 320, 1, false, false, -1})},
        {15, 43, make_mesh_payload({"ExplicitDrop", 320, 1, true, false, -1})},
        {16, 43, make_mesh_payload({"BakeOnlyMesh", 320, 1, false, false, -1})},
        {17, 43, make_mesh_payload({"PreloadedMesh", 320, 1, false, false, -1})},
    };
    write_bytes(data_dir / "level0", build_serialized_file(level0_objs));

    MockDevice dev;
    set_device_for_test(&dev);

    expect(assets::open(data_dir.string(), schema_dir.string()), "open synthetic AssetDatabase");
    SerializedFile* level0 = assets::db().file("level0");
    expect(level0 != nullptr, "level0 opened");
    if (!level0) return 1;

    test_released_mesh_sources();

    auto load_mesh = [&](int64_t path_id) -> Mesh* {
        Object* o = assets::load(assets::db().find(level0, path_id));
        return o && o->class_id == ClassID::Mesh ? static_cast<Mesh*>(o) : nullptr;
    };

    test::set_env("RADICAL_MESH_PRELOAD", "1");
    Mesh* warm = load_mesh(17);
    test::set_env("RADICAL_MESH_PRELOAD", "0");
    expect(warm && warm->is_source_loaded() && warm->has_cpu_data() && warm->vertex_count() == 320 &&
               !warm->readable && warm->has_channel(0),
           "opt-in preload materializes CPU geometry and preserves metadata");

    // 1. Demand-load lifecycle + Bug #1 regression (packed_ib survives bounds edit / MarkModified + set_submesh_count rejected)
    {
        Mesh* m = load_mesh(10);
        expect(m != nullptr && !m->is_source_loaded(), "1: StaticMulti loaded header-only (is_source_loaded == false)");
        expect(m->vertex_count() == 320 && m->submesh_count() == 3 && m->has_channel(0) && !m->readable,
               "1: header metadata populated without reading vertex/index blobs");

        Vector3 c, e;
        expect(m->static_batch_bounds(0, 1, c, e) && near(c.x, 10.0f) && near(e.x, 1.0f),
               "1: static_batch_bounds(0,1) reads serialized submesh localAABB");
        expect(!m->is_source_loaded(), "1: static_batch_bounds() does not materialize blobs");

        const uint64_t rev0 = m->revision();
        const int subs[3] = {0, 1, 2};
        gfx::DrawCall base{};
        gfx::VertexAttrib attribs[Mesh::kChannels]{};
        std::vector<gfx::DrawIndexRange> ranges;
        expect(m->gather_packed_submesh_runs(subs, 3, base, attribs, ranges) && ranges.size() == 1 &&
                   ranges[0].index_count == 9,
               "1: first gather_packed_submesh_runs materializes and packs 3 submeshes");
        expect(m->is_source_loaded() && !m->has_cpu_data() && m->revision() == rev0,
               "1: first draw auto-drops CPU blobs while preserving revision()");

        // Bug #1 regression: Mesh.bounds = ... (changed()) and set_submesh_count() on !readable mesh
        m->center = {1.0f, 2.0f, 3.0f};
        m->changed();
        m->set_submesh_count(1);  // must be rejected on !readable mesh
        expect(m->submesh_count() == 3, "1: set_submesh_count() rejected on !readable mesh");

        gfx::DrawCall after_bounds{};
        expect(m->geometry(2, after_bounds, attribs) && after_bounds.index_buffer == base.index_buffer &&
                   after_bounds.index_count == 3,
               "1: multi-submesh packed_ib survives Mesh::changed() after auto-drop");

        // Late ensure_cpu_data() reloads CPU blobs with stable revision and suppresses re-drop thrashing.
        const uint64_t rev_before_reload = m->revision();
        expect(m->ensure_cpu_data() && m->has_cpu_data() && m->revision() == rev_before_reload,
               "1: late ensure_cpu_data() reloads CPU blobs with stable revision()");
        gfx::DrawCall after_reload{};
        expect(m->geometry(0, after_reload, attribs) && m->has_cpu_data(),
               "1: subsequent geometry() keeps CPU blobs resident (no reload/drop thrashing)");
    }

    // 2. Demand loading after release_object_table()
    {
        Mesh* m = load_mesh(11);
        expect(m != nullptr && !m->is_source_loaded(), "2: SceneEmbedded starts unloaded");
        assets::db().release_object_table(level0);
        expect(level0->object_table_released(), "2: level0 object table released");

        gfx::DrawCall dc{};
        gfx::VertexAttrib attribs[Mesh::kChannels]{};
        expect(m->geometry(0, dc, attribs) && m->is_source_loaded() && !m->has_cpu_data() &&
                   level0->object_table_released(),
               "2: demand-load + auto-drop works after release_object_table() and re-releases table");
        expect(m->ensure_cpu_data() && m->has_cpu_data() && level0->object_table_released(),
               "2: late ensure_cpu_data() works after release_object_table() and re-releases table");
        expect(level0->ensure_object_table(), "2: restore level0 object table");
    }

    // 3. Bug #2 regression: rigid_single_bone_index() on unloaded demand-loaded skinned mesh
    {
        Mesh* m = load_mesh(12);
        expect(m != nullptr && !m->is_source_loaded(), "3: RigidSkinned starts unloaded");
        expect(m->rigid_single_bone_index() == 2 && m->is_rigid_single_bone() && m->is_source_loaded(),
               "3: rigid_single_bone_index() materializes unloaded skinned mesh and returns bone 2");
    }

    // 4. Bug #5 regression: positions_collapsed() preserved across auto-drop
    {
        Mesh* m = load_mesh(13);
        expect(m != nullptr && !m->is_source_loaded(), "4: CollapsedMesh starts unloaded");
        gfx::DrawCall dc{};
        gfx::VertexAttrib attribs[Mesh::kChannels]{};
        expect(m->geometry(0, dc, attribs) && !m->has_cpu_data(), "4: CollapsedMesh drawn and auto-dropped");
        expect(m->positions_collapsed(), "4: positions_collapsed() remains true after auto-drop");
    }

    // 5. Bug #3 regression: CanvasRenderer::set_mesh() and bake_skinned_mesh() on auto-dropped !readable mesh
    {
        Mesh* m = load_mesh(14);
        gfx::DrawCall dc{};
        gfx::VertexAttrib attribs[Mesh::kChannels]{};
        expect(m && m->geometry(0, dc, attribs) && !m->has_cpu_data(), "5: UiAndBakeMesh drawn and auto-dropped");

        auto* go = new GameObject();
        auto* cr = new CanvasRenderer();
        go->add_component(cr);
        cr->set_mesh(m);
        expect(m->has_cpu_data() && cr->data() && cr->data()->mesh_data.vertex_count == 320 &&
                   !cr->data()->mesh_data.channels.empty(),
               "5: CanvasRenderer::set_mesh() reloads auto-dropped serialized mesh");

        // Also test bake_skinned_mesh() on a dedicated auto-dropped !readable mesh via SkinnedMeshRenderer unskinned path.
        Mesh* m_bake = load_mesh(16);
        expect(m_bake && m_bake->geometry(0, dc, attribs) && !m_bake->has_cpu_data(),
               "5: BakeOnlyMesh drawn and auto-dropped before bake_skinned_mesh()");
        auto* smr_go = new GameObject();
        smr_go->add_component(new Transform());
        auto* smr = new SkinnedMeshRenderer();
        smr->mesh_id = m_bake->instance_id;
        smr_go->add_component(smr);
        Mesh baked;
        expect(bake_skinned_mesh(*smr, baked, false) && m_bake->has_cpu_data() && baked.vertex_count() == 320,
               "5: bake_skinned_mesh() reloads auto-dropped serialized !readable mesh");
        retire_object(smr_go);
        retire_object(go);
    }

    // 6. ensure_cpu_data() returns false on runtime-created or explicitly UploadMeshData(true)-dropped meshes
    {
        Mesh* explicit_m = load_mesh(15);
        expect(explicit_m && explicit_m->readable, "6: ExplicitDrop is readable");
        explicit_m->upload_mesh_data(/*no_longer_readable=*/true);
        expect(!explicit_m->has_cpu_data() && !explicit_m->ensure_cpu_data(),
               "6: ensure_cpu_data() returns false after explicit UploadMeshData(true)");

        Mesh runtime_m;
        std::vector<Vector3> pos(320, {1, 2, 3});
        runtime_m.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos.data()), 320, true);
        const uint32_t tri[3] = {0, 1, 2};
        runtime_m.set_indices(0, 0, tri, 3, false, 0);
        runtime_m.readable = false;
        gfx::DrawCall dc{};
        gfx::VertexAttrib attribs[Mesh::kChannels]{};
        expect(runtime_m.geometry(0, dc, attribs) && !runtime_m.has_cpu_data() && !runtime_m.ensure_cpu_data(),
               "6: ensure_cpu_data() returns false on auto-dropped runtime mesh (!source)");
    }

    set_device_for_test(nullptr);
    flush_graveyard();
    fs::remove_all(root, ec);

    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
