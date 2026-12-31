// Multi-bundle AssetDatabase, AssetBundle class 142 parsing, cross-bundle archive:/CAB-* resolution,
// stripped "0.0.0" Unity version schema fallback, streamed-scene AssetBundle lookup, LoadSceneAsync
// immediate pending Scene handle registration, AsyncOperation synchronous completion, and icall registration.
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "assets/asset_bundle.h"
#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "assets/scene.h"
#include "core/object.h"
#include "lz4.h"
#include "player/player.h"
#include "render/material.h"
#include "render/objects.h"
#include "render/shader.h"
#include "scripting/icalls.h"
#include "serialize/asset_db.h"
#include "serialize/bundle.h"
#include "serialize/classes.h"
#include "serialize/io.h"
#include "serialize/schema.h"
#include "serialize/serialized_file.h"
#include "serialize/typetree.h"
#include "test_assert.h"
#include "test_runner.h"

namespace {

using namespace radical;
using namespace radical::serialize;
using namespace radical::test;

struct ByteWriter {
    std::vector<uint8_t> buf;
    bool big = false;

    explicit ByteWriter(bool big_endian = false) : big(big_endian) {}

    void u8(uint8_t v) { buf.push_back(v); }
    void boolean(bool v) { u8(v ? 1 : 0); }
    void u16(uint16_t v) {
        if (big) {
            u8(static_cast<uint8_t>(v >> 8));
            u8(static_cast<uint8_t>(v));
        } else {
            u8(static_cast<uint8_t>(v));
            u8(static_cast<uint8_t>(v >> 8));
        }
    }
    void i16(int16_t v) { u16(static_cast<uint16_t>(v)); }
    void u32(uint32_t v) {
        if (big) {
            for (int s = 24; s >= 0; s -= 8) u8(static_cast<uint8_t>(v >> s));
        } else {
            for (int s = 0; s <= 24; s += 8) u8(static_cast<uint8_t>(v >> s));
        }
    }
    void i32(int32_t v) { u32(static_cast<uint32_t>(v)); }
    void u64(uint64_t v) {
        if (big) {
            for (int s = 56; s >= 0; s -= 8) u8(static_cast<uint8_t>(v >> s));
        } else {
            for (int s = 0; s <= 56; s += 8) u8(static_cast<uint8_t>(v >> s));
        }
    }
    void i64(int64_t v) { u64(static_cast<uint64_t>(v)); }
    void raw(const void* p, size_t n) {
        const auto* b = static_cast<const uint8_t*>(p);
        buf.insert(buf.end(), b, b + n);
    }
    void cstr(const std::string& s) {
        raw(s.data(), s.size());
        u8(0);
    }
    void align(size_t a = 4) {
        while (buf.size() % a != 0) u8(0);
    }
    void aligned_string(const std::string& s) {
        i32(static_cast<int32_t>(s.size()));
        raw(s.data(), s.size());
        align(4);
    }
};

// In-memory IFileSystem for synthetic data_dir + schema_dir tests.
class MemFS final : public IFileSystem {
public:
    void put(const std::string& path, std::vector<uint8_t> data) {
        files_[normalize(path)] = std::move(data);
    }
    std::unique_ptr<IFile> open(const std::string& path) override {
        auto it = files_.find(normalize(path));
        if (it == files_.end()) return nullptr;
        return std::make_unique<MemoryFile>(it->second);
    }

private:
    static std::string normalize(std::string s) {
        for (char& c : s) {
            if (c == '\\') c = '/';
            else if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
        }
        return s;
    }
    std::unordered_map<std::string, std::vector<uint8_t>> files_;
};

void write_typetree_blob_v22(ByteWriter& w, const TypeTree& tree) {
    w.i32(static_cast<int32_t>(tree.nodes.size()));
    w.i32(static_cast<int32_t>(tree.strings.size()));
    for (size_t i = 0; i < tree.nodes.size(); ++i) {
        const TypeNode& n = tree.nodes[i];
        w.i16(n.version);
        w.u8(n.level);
        w.u8(n.type_flags);
        w.u32(n.type);
        w.u32(n.name);
        w.i32(n.byte_size);
        w.i32(static_cast<int32_t>(i));
        w.u32(n.meta_flag);
        w.u64(0);
    }
    w.raw(tree.strings.data(), tree.strings.size());
}

TypeTree make_text_asset_tree() {
    TypeTree t;
    t.class_id = unity::TextAsset::kClassId;
    t.add_node(0, "TextAsset", "Base", -1, 0, 1, 0);
    t.add_node(1, "string", "m_Name", -1, 0, 1, 0);
    t.add_node(2, "Array", "Array", -1, kAlignFlag, 1, 0);
    t.add_node(3, "int", "size", 4, 0, 1, 0);
    t.add_node(3, "char", "data", 1, 0, 1, 0);
    t.add_node(1, "string", "m_Script", -1, 0, 1, 0);
    t.add_node(2, "Array", "Array", -1, kAlignFlag, 1, 0);
    t.add_node(3, "int", "size", 4, 0, 1, 0);
    t.add_node(3, "char", "data", 1, 0, 1, 0);
    expect(t.finish(), "make_text_asset_tree finish()", false);
    return t;
}

TypeTree make_shader_stub_tree() {
    TypeTree t;
    t.class_id = unity::Shader::kClassId;
    t.add_node(0, "Shader", "Base", -1, 0, 1, 0);
    t.add_node(1, "string", "m_Name", -1, 0, 1, 0);
    t.add_node(2, "Array", "Array", -1, kAlignFlag, 1, 0);
    t.add_node(3, "int", "size", 4, 0, 1, 0);
    t.add_node(3, "char", "data", 1, 0, 1, 0);
    expect(t.finish(), "make_shader_stub_tree finish()", false);
    return t;
}

std::vector<uint8_t> encode_shader_stub(const std::string& name) {
    ByteWriter w(false);
    w.aligned_string(name);
    return w.buf;
}

TypeTree make_texture2d_tree() {
    TypeTree t;
    t.class_id = unity::Texture2D::kClassId;
    t.add_node(0, "Texture2D", "Base", -1, 0, 1, 0);
    t.add_node(1, "string", "m_Name", -1, 0, 1, 0);
    t.add_node(2, "Array", "Array", -1, kAlignFlag, 1, 0);
    t.add_node(3, "int", "size", 4, 0, 1, 0);
    t.add_node(3, "char", "data", 1, 0, 1, 0);
    t.add_node(1, "int", "m_Width", 4, 0, 1, 0);
    t.add_node(1, "int", "m_Height", 4, 0, 1, 0);
    t.add_node(1, "unsigned int", "m_CompleteImageSize", 4, 0, 1, 0);
    t.add_node(1, "int", "m_TextureFormat", 4, 0, 1, 0);
    t.add_node(1, "int", "m_MipCount", 4, 0, 1, 0);
    t.add_node(1, "bool", "m_IsReadable", 1, kAlignFlag, 1, 0);
    t.add_node(1, "int", "m_ImageCount", 4, 0, 1, 0);
    t.add_node(1, "int", "m_TextureDimension", 4, 0, 1, 0);
    t.add_node(1, "GLTextureSettings", "m_TextureSettings", 24, 0, 1, 0);
    t.add_node(2, "int", "m_FilterMode", 4, 0, 1, 0);
    t.add_node(2, "int", "m_Aniso", 4, 0, 1, 0);
    t.add_node(2, "float", "m_MipBias", 4, 0, 1, 0);
    t.add_node(2, "int", "m_WrapU", 4, 0, 1, 0);
    t.add_node(2, "int", "m_WrapV", 4, 0, 1, 0);
    t.add_node(2, "int", "m_WrapW", 4, 0, 1, 0);
    t.add_node(1, "int", "m_ColorSpace", 4, 0, 1, 0);
    t.add_node(1, "TypelessData", "image data", -1, kAlignFlag, 1, 0);
    t.add_node(2, "int", "size", 4, 0, 1, 0);
    t.add_node(2, "UInt8", "data", 1, 0, 1, 0);
    t.add_node(1, "StreamingInfo", "m_StreamData", -1, 0, 1, 0);
    t.add_node(2, "UInt64", "offset", 8, 0, 1, 0);
    t.add_node(2, "UInt64", "size", 8, 0, 1, 0);
    t.add_node(2, "string", "path", -1, 0, 1, 0);
    t.add_node(3, "Array", "Array", -1, kAlignFlag, 1, 0);
    t.add_node(4, "int", "size", 4, 0, 1, 0);
    t.add_node(4, "char", "data", 1, 0, 1, 0);
    expect(t.finish(), "make_texture2d_tree finish()", false);
    return t;
}

std::vector<uint8_t> encode_streamed_texture2d(const std::string& name, int32_t w, int32_t h,
                                               const std::string& stream_path, uint64_t stream_offset,
                                               uint64_t stream_size) {
    ByteWriter bw(false);
    bw.aligned_string(name);
    bw.i32(w);
    bw.i32(h);
    bw.u32(static_cast<uint32_t>(stream_size));
    bw.i32(4);  // TextureFormat::RGBA32
    bw.i32(1);  // mip_count
    bw.boolean(true);
    bw.align(4);
    bw.i32(1);  // image_count
    bw.i32(2);  // dimension 2D
    bw.i32(1);  // filter bilinear
    bw.i32(1);  // aniso
    bw.u32(0);  // mip_bias 0.0f
    bw.i32(0);  // wrap U
    bw.i32(0);  // wrap V
    bw.i32(0);  // wrap W
    bw.i32(0);  // color space
    bw.i32(0);  // empty inline image data
    bw.u64(stream_offset);
    bw.u64(stream_size);
    bw.aligned_string(stream_path);
    return bw.buf;
}

TypeTree make_game_object_tree() {
    TypeTree t;
    t.class_id = unity::GameObject::kClassId;
    t.add_node(0, "GameObject", "Base", -1, 0, 1, 0);
    t.add_node(1, "vector", "m_Component", -1, 0, 1, 0);
    t.add_node(2, "Array", "Array", -1, 0, 1, 0);
    t.add_node(3, "int", "size", 4, 0, 1, 0);
    t.add_node(3, "ComponentPair", "data", 12, 0, 1, 0);
    t.add_node(4, "PPtr<Component>", "component", 12, 0, 1, 0);
    t.add_node(5, "int", "m_FileID", 4, 0, 1, 0);
    t.add_node(5, "SInt64", "m_PathID", 8, 0, 1, 0);
    t.add_node(1, "unsigned int", "m_Layer", 4, 0, 1, 0);
    t.add_node(1, "string", "m_Name", -1, 0, 1, 0);
    t.add_node(2, "Array", "Array", -1, kAlignFlag, 1, 0);
    t.add_node(3, "int", "size", 4, 0, 1, 0);
    t.add_node(3, "char", "data", 1, 0, 1, 0);
    t.add_node(1, "UInt16", "m_Tag", 2, 0, 1, 0);
    t.add_node(1, "bool", "m_IsActive", 1, kAlignFlag, 1, 0);
    expect(t.finish(), "make_game_object_tree finish()", false);
    return t;
}

TypeTree make_transform_tree() {
    TypeTree t;
    t.class_id = unity::Transform::kClassId;
    t.add_node(0, "Transform", "Base", -1, 0, 1, 0);
    t.add_node(1, "PPtr<GameObject>", "m_GameObject", 12, 0, 1, 0);
    t.add_node(2, "int", "m_FileID", 4, 0, 1, 0);
    t.add_node(2, "SInt64", "m_PathID", 8, 0, 1, 0);
    t.add_node(1, "Quaternionf", "m_LocalRotation", 16, 0, 1, 0);
    t.add_node(2, "float", "x", 4, 0, 1, 0);
    t.add_node(2, "float", "y", 4, 0, 1, 0);
    t.add_node(2, "float", "z", 4, 0, 1, 0);
    t.add_node(2, "float", "w", 4, 0, 1, 0);
    t.add_node(1, "Vector3f", "m_LocalPosition", 12, 0, 1, 0);
    t.add_node(2, "float", "x", 4, 0, 1, 0);
    t.add_node(2, "float", "y", 4, 0, 1, 0);
    t.add_node(2, "float", "z", 4, 0, 1, 0);
    t.add_node(1, "Vector3f", "m_LocalScale", 12, 0, 1, 0);
    t.add_node(2, "float", "x", 4, 0, 1, 0);
    t.add_node(2, "float", "y", 4, 0, 1, 0);
    t.add_node(2, "float", "z", 4, 0, 1, 0);
    t.add_node(1, "vector", "m_Children", -1, 0, 1, 0);
    t.add_node(2, "Array", "Array", -1, 0, 1, 0);
    t.add_node(3, "int", "size", 4, 0, 1, 0);
    t.add_node(3, "PPtr<Transform>", "data", 12, 0, 1, 0);
    t.add_node(4, "int", "m_FileID", 4, 0, 1, 0);
    t.add_node(4, "SInt64", "m_PathID", 8, 0, 1, 0);
    t.add_node(1, "PPtr<Transform>", "m_Father", 12, 0, 1, 0);
    t.add_node(2, "int", "m_FileID", 4, 0, 1, 0);
    t.add_node(2, "SInt64", "m_PathID", 8, 0, 1, 0);
    expect(t.finish(), "make_transform_tree finish()", false);
    return t;
}

std::vector<uint8_t> encode_game_object(const std::string& name, int64_t transform_path_id) {
    ByteWriter w(false);
    w.i32(1);
    w.i32(0);
    w.i64(transform_path_id);
    w.u32(0);
    w.aligned_string(name);
    w.u16(0);
    w.boolean(true);
    w.align(4);
    return w.buf;
}

std::vector<uint8_t> encode_transform(int64_t go_path_id) {
    ByteWriter w(false);
    auto f32 = [&](float v) {
        uint32_t bits = 0;
        std::memcpy(&bits, &v, 4);
        w.u32(bits);
    };
    w.i32(0);
    w.i64(go_path_id);
    f32(0.0f); f32(0.0f); f32(0.0f); f32(1.0f);
    f32(0.0f); f32(0.0f); f32(0.0f);
    f32(1.0f); f32(1.0f); f32(1.0f);
    w.i32(0);  // m_Children
    w.i32(0);
    w.i64(0);  // m_Father
    return w.buf;
}

uint32_t compute_ieee_crc32(const std::vector<uint8_t>& data) {
    uint32_t crc = 0xFFFFFFFFu;
    for (uint8_t b : data) {
        crc ^= b;
        for (int i = 0; i < 8; ++i) crc = (crc & 1u) ? (0xEDB88320u ^ (crc >> 1)) : (crc >> 1);
    }
    return crc ^ 0xFFFFFFFFu;
}

TypeTree make_asset_bundle_tree() {
    TypeTree t;
    t.class_id = unity::AssetBundle::kClassId;
    t.add_node(0, "AssetBundle", "Base", -1, 0, 1, 0);
    t.add_node(1, "string", "m_Name", -1, 0, 1, 0);
    t.add_node(2, "Array", "Array", -1, kAlignFlag, 1, 0);
    t.add_node(3, "int", "size", 4, 0, 1, 0);
    t.add_node(3, "char", "data", 1, 0, 1, 0);

    t.add_node(1, "vector", "m_PreloadTable", -1, 0, 1, 0);
    t.add_node(2, "Array", "Array", -1, kAlignFlag, 1, 0);
    t.add_node(3, "int", "size", 4, 0, 1, 0);
    t.add_node(3, "PPtr<Object>", "data", 12, 0, 1, 0);
    t.add_node(4, "int", "m_FileID", 4, 0, 1, 0);
    t.add_node(4, "SInt64", "m_PathID", 8, 0, 1, 0);

    t.add_node(1, "map", "m_Container", -1, 0, 1, 0);
    t.add_node(2, "Array", "Array", -1, 0, 1, 0);
    t.add_node(3, "int", "size", 4, 0, 1, 0);
    t.add_node(3, "pair", "data", -1, 0, 1, 0);
    t.add_node(4, "string", "first", -1, 0, 1, 0);
    t.add_node(5, "Array", "Array", -1, kAlignFlag, 1, 0);
    t.add_node(6, "int", "size", 4, 0, 1, 0);
    t.add_node(6, "char", "data", 1, 0, 1, 0);
    t.add_node(4, "AssetInfo", "second", 20, 0, 1, 0);
    t.add_node(5, "int", "preloadIndex", 4, 0, 1, 0);
    t.add_node(5, "int", "preloadSize", 4, 0, 1, 0);
    t.add_node(5, "PPtr<Object>", "asset", 12, 0, 1, 0);
    t.add_node(6, "int", "m_FileID", 4, 0, 1, 0);
    t.add_node(6, "SInt64", "m_PathID", 8, 0, 1, 0);

    t.add_node(1, "AssetInfo", "m_MainAsset", 20, 0, 1, 0);
    t.add_node(2, "int", "preloadIndex", 4, 0, 1, 0);
    t.add_node(2, "int", "preloadSize", 4, 0, 1, 0);
    t.add_node(2, "PPtr<Object>", "asset", 12, 0, 1, 0);
    t.add_node(3, "int", "m_FileID", 4, 0, 1, 0);
    t.add_node(3, "SInt64", "m_PathID", 8, 0, 1, 0);

    t.add_node(1, "string", "m_AssetBundleName", -1, 0, 1, 0);
    t.add_node(2, "Array", "Array", -1, kAlignFlag, 1, 0);
    t.add_node(3, "int", "size", 4, 0, 1, 0);
    t.add_node(3, "char", "data", 1, 0, 1, 0);

    t.add_node(1, "bool", "m_IsStreamedSceneAssetBundle", 1, kAlignFlag, 1, 0);

    t.add_node(1, "map", "m_SceneHashes", -1, 0, 1, 0);
    t.add_node(2, "Array", "Array", -1, 0, 1, 0);
    t.add_node(3, "int", "size", 4, 0, 1, 0);
    t.add_node(3, "pair", "data", -1, 0, 1, 0);
    t.add_node(4, "string", "first", -1, 0, 1, 0);
    t.add_node(5, "Array", "Array", -1, kAlignFlag, 1, 0);
    t.add_node(6, "int", "size", 4, 0, 1, 0);
    t.add_node(6, "char", "data", 1, 0, 1, 0);
    t.add_node(4, "string", "second", -1, 0, 1, 0);
    t.add_node(5, "Array", "Array", -1, kAlignFlag, 1, 0);
    t.add_node(6, "int", "size", 4, 0, 1, 0);
    t.add_node(6, "char", "data", 1, 0, 1, 0);

    expect(t.finish(), "make_asset_bundle_tree finish()", false);
    return t;
}

std::vector<uint8_t> encode_text_asset(const std::string& name, const std::string& text) {
    ByteWriter w(false);
    w.aligned_string(name);
    w.aligned_string(text);
    return w.buf;
}

std::vector<uint8_t> encode_asset_bundle(const unity::AssetBundle& ab) {
    ByteWriter w(false);
    w.aligned_string(ab.name);
    w.i32(static_cast<int32_t>(ab.preload_table.size()));
    for (const auto& p : ab.preload_table) {
        w.i32(p.file_id);
        w.i64(p.path_id);
    }
    w.align(4);
    w.i32(static_cast<int32_t>(ab.container.size()));
    for (const auto& c : ab.container) {
        w.aligned_string(c.path);
        w.i32(c.info.preload_index);
        w.i32(c.info.preload_size);
        w.i32(c.info.asset.file_id);
        w.i64(c.info.asset.path_id);
    }
    w.i32(ab.main_asset.preload_index);
    w.i32(ab.main_asset.preload_size);
    w.i32(ab.main_asset.asset.file_id);
    w.i64(ab.main_asset.asset.path_id);
    w.aligned_string(ab.asset_bundle_name);
    w.boolean(ab.is_streamed_scene);
    w.align(4);
    w.i32(static_cast<int32_t>(ab.scene_hashes.size()));
    for (const auto& sh : ab.scene_hashes) {
        w.aligned_string(sh.path);
        w.aligned_string(sh.hash);
    }
    return w.buf;
}

struct SyntheticObj {
    int64_t path_id;
    int32_t type_index;
    std::vector<uint8_t> payload;
};

std::vector<uint8_t> build_v22_file(const std::string& unity_version, bool embed_trees,
                                    const std::vector<TypeTree>& trees,
                                    const std::vector<SyntheticObj>& objs,
                                    const std::vector<std::string>& externals = {}) {
    ByteWriter meta(false);
    meta.buf.resize(48, 0);
    meta.cstr(unity_version);
    meta.i32(19);
    meta.boolean(embed_trees);

    meta.i32(static_cast<int32_t>(trees.size()));
    for (const TypeTree& t : trees) {
        meta.i32(t.class_id);
        meta.boolean(false);
        meta.i16(-1);
        meta.raw(t.layout_hash(), 16);
        if (embed_trees) {
            write_typetree_blob_v22(meta, t);
            meta.i32(0);
        }
    }

    std::vector<uint64_t> rel_offsets;
    uint64_t cur_rel = 0;
    for (const auto& o : objs) {
        cur_rel = (cur_rel + 7) & ~uint64_t(7);
        rel_offsets.push_back(cur_rel);
        cur_rel += o.payload.size();
    }
    meta.i32(static_cast<int32_t>(objs.size()));
    for (size_t i = 0; i < objs.size(); ++i) {
        meta.align(4);
        meta.i64(objs[i].path_id);
        meta.u64(rel_offsets[i]);
        meta.u32(static_cast<uint32_t>(objs[i].payload.size()));
        meta.i32(objs[i].type_index);
    }

    meta.i32(0);  // scripts
    meta.i32(static_cast<int32_t>(externals.size()));
    for (const std::string& ep : externals) {
        meta.cstr("");
        uint8_t guid[16] = {};
        meta.raw(guid, 16);
        meta.i32(0);
        meta.cstr(ep);
    }
    meta.i32(0);  // ref types
    meta.cstr("");

    const uint32_t metadata_size = static_cast<uint32_t>(meta.buf.size() - 48);
    meta.align(16);
    const uint64_t data_offset = meta.buf.size();
    for (size_t i = 0; i < objs.size(); ++i) {
        const size_t target = static_cast<size_t>(data_offset + rel_offsets[i]);
        if (meta.buf.size() < target) meta.buf.resize(target, 0);
        meta.raw(objs[i].payload.data(), objs[i].payload.size());
    }
    const uint64_t total_size = meta.buf.size();

    ByteWriter hdr(true);
    hdr.u32(0);
    hdr.u32(0);
    hdr.u32(22);
    hdr.u32(0);
    hdr.u8(0);
    hdr.u8(0); hdr.u8(0); hdr.u8(0);
    hdr.u32(metadata_size);
    hdr.u64(total_size);
    hdr.u64(data_offset);
    hdr.u64(0);
    std::memcpy(meta.buf.data(), hdr.buf.data(), 48);
    return meta.buf;
}

std::vector<uint8_t> build_scene_serialized_file(const std::string& root_go_name) {
    TypeTree t_go = make_game_object_tree();
    TypeTree t_tr = make_transform_tree();
    return build_v22_file("6000.0.61f1", true, {t_go, t_tr},
                          {{1000, 0, encode_game_object(root_go_name, 1001)},
                           {1001, 1, encode_transform(1000)}});
}

std::vector<uint8_t> lz4_compress(const uint8_t* src, size_t len) {
    int bound = LZ4_compressBound(static_cast<int>(len));
    std::vector<uint8_t> out(static_cast<size_t>(bound));
    int written = LZ4_compress_default(reinterpret_cast<const char*>(src), reinterpret_cast<char*>(out.data()),
                                       static_cast<int>(len), bound);
    expect(written > 0, "LZ4_compress_default succeeded", false);
    out.resize(static_cast<size_t>(written));
    return out;
}

struct BundleMemberSpec {
    std::string path;
    uint32_t flags;
    std::vector<uint8_t> data;
};

std::vector<uint8_t> build_unityfs_bundle(const std::vector<BundleMemberSpec>& members,
                                          const std::string& revision = "6000.0.61f1",
                                          size_t block_size = 512) {
    std::vector<uint8_t> stream;
    std::vector<uint64_t> offsets;
    for (const auto& m : members) {
        offsets.push_back(stream.size());
        stream.insert(stream.end(), m.data.begin(), m.data.end());
    }
    struct Blk { uint32_t uncomp; std::vector<uint8_t> comp; };
    std::vector<Blk> blocks;
    for (size_t off = 0; off < stream.size(); off += block_size) {
        size_t chunk = std::min(block_size, stream.size() - off);
        blocks.push_back({static_cast<uint32_t>(chunk), lz4_compress(stream.data() + off, chunk)});
    }
    ByteWriter info(true);
    uint8_t hash[16] = {};
    info.raw(hash, 16);
    info.i32(static_cast<int32_t>(blocks.size()));
    for (const auto& b : blocks) {
        info.u32(b.uncomp);
        info.u32(static_cast<uint32_t>(b.comp.size()));
        info.u16(2);  // LZ4
    }
    info.i32(static_cast<int32_t>(members.size()));
    for (size_t i = 0; i < members.size(); ++i) {
        info.u64(offsets[i]);
        info.u64(members[i].data.size());
        info.u32(members[i].flags);
        info.cstr(members[i].path);
    }
    std::vector<uint8_t> packed_info = lz4_compress(info.buf.data(), info.buf.size());

    ByteWriter out(true);
    out.cstr("UnityFS");
    out.u32(7);
    out.cstr("5.x.x");
    out.cstr(revision);
    const size_t total_pos = out.buf.size();
    out.u64(0);
    out.u32(static_cast<uint32_t>(packed_info.size()));
    out.u32(static_cast<uint32_t>(info.buf.size()));
    out.u32(2u | 0x40u | 0x200u);
    out.align(16);
    out.raw(packed_info.data(), packed_info.size());
    out.align(16);
    for (const auto& b : blocks) out.raw(b.comp.data(), b.comp.size());

    const uint64_t total = out.buf.size();
    for (int i = 0; i < 8; ++i) out.buf[total_pos + i] = static_cast<uint8_t>(total >> (56 - i * 8));
    return out.buf;
}

// Builds a minimal RTTS v1 schema binary containing `trees`.
std::vector<uint8_t> build_rtts_schema(const std::string& version, const std::vector<TypeTree>& trees) {
    std::vector<std::string> strings;
    std::unordered_map<std::string, uint32_t> str_idx;
    auto intern = [&](const std::string& s) -> uint32_t {
        auto it = str_idx.find(s);
        if (it != str_idx.end()) return it->second;
        uint32_t id = static_cast<uint32_t>(strings.size());
        strings.push_back(s);
        str_idx[s] = id;
        return id;
    };
    intern("");
    for (const TypeTree& t : trees) {
        intern(t.type(0));
        for (size_t i = 0; i < t.nodes.size(); ++i) {
            intern(t.type(i));
            intern(t.name(i));
        }
    }
    ByteWriter w(false);
    auto write_str = [&](const std::string& s) {
        w.u32(static_cast<uint32_t>(s.size()));
        w.raw(s.data(), s.size());
    };
    w.raw("RTTS", 4);
    w.u32(1);
    write_str(version);
    write_str("synthetic");
    w.u32(static_cast<uint32_t>(strings.size()));
    for (const std::string& s : strings) write_str(s);
    w.u32(0);  // common strings
    w.u32(static_cast<uint32_t>(trees.size()));
    for (const TypeTree& t : trees) {
        w.i32(t.class_id);
        w.u32(intern(t.type(0)));
        w.u32(intern(""));
        w.u32(0);  // flags
        w.u64(0);  // tpk_version
        w.u32(static_cast<uint32_t>(t.nodes.size()));
        for (size_t i = 0; i < t.nodes.size(); ++i) {
            const TypeNode& n = t.nodes[i];
            w.u8(n.level);
            w.u8(n.type_flags);
            w.i16(n.version);
            w.u32(intern(t.type(i)));
            w.u32(intern(t.name(i)));
            w.i32(n.byte_size);
            w.u32(n.meta_flag);
        }
    }
    return w.buf;
}

void test_multi_bundle_cross_externals_and_streams() {
    TypeTree t_text = make_text_asset_tree();
    TypeTree t_ab = make_asset_bundle_tree();

    // Bundle B holds a shared TextAsset (path_id 200) and a .resS stream.
    std::vector<uint8_t> sf_b_bytes = build_v22_file(
        "6000.0.61f1", true, {t_text},
        {{200, 0, encode_text_asset("SharedLore", "Across bundles!")}});
    std::vector<uint8_t> ress_b = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80};
    auto bundle_b = Bundle::open(std::make_shared<MemoryFile>(
        build_unityfs_bundle({{"CAB-bbb", 4, sf_b_bytes}, {"CAB-bbb.resS", 0, ress_b}})));
    expect(bundle_b != nullptr, "Bundle B opens");

    // Bundle A holds an AssetBundle metadata object whose m_Container points at local TextAsset (100)
    // AND cross-bundle external "archive:/CAB-bbb/CAB-bbb" (file_id=1, path_id=200)!
    unity::AssetBundle ab_meta;
    ab_meta.name = "bundle_a";
    ab_meta.asset_bundle_name = "bundle_a";
    ab_meta.main_asset = {0, 1, {0, 100}};
    ab_meta.container.push_back({"Assets/Text/Local.txt", {0, 1, {0, 100}}});
    ab_meta.container.push_back({"Assets/Text/Shared.txt", {1, 1, {1, 200}}});
    std::vector<uint8_t> sf_a_bytes = build_v22_file(
        "6000.0.61f1", true, {t_text, t_ab},
        {{100, 0, encode_text_asset("LocalNote", "Inside A")},
         {1, 1, encode_asset_bundle(ab_meta)}},
        {"archive:/CAB-bbb/CAB-bbb"});
    auto bundle_a = Bundle::open(std::make_shared<MemoryFile>(
        build_unityfs_bundle({{"CAB-aaa", 4, sf_a_bytes}})));
    expect(bundle_a != nullptr, "Bundle A opens");

    MemFS fs;
    AssetDatabase db(fs, "data", "schemas");
    db.mount_bundle(bundle_a);

    // Same file via short name and archive:/CAB-aaa/CAB-aaa.
    SerializedFile* sfa1 = db.file("CAB-aaa");
    SerializedFile* sfa2 = db.file("archive:/CAB-aaa/CAB-aaa");
    expect(sfa1 != nullptr && sfa1 == sfa2, "CAB-aaa and archive:/CAB-aaa/CAB-aaa resolve to same SerializedFile");
    expect(db.has_file("archive:/CAB-aaa/CAB-aaa"), "has_file matches mounted bundle member");

    // Before Bundle B is mounted, cross-bundle external and stream return null (and populate negative caches).
    expect(db.external(sfa1, 1) == nullptr, "unmounted cross-bundle external initially null");
    expect(db.open_stream("archive:/CAB-bbb/CAB-bbb.resS") == nullptr, "unmounted stream initially null");
    std::vector<uint8_t> stream_out;
    unity::StreamRef sr{"archive:/CAB-bbb/CAB-bbb.resS", 2, 4};
    expect(!db.read_stream(sr, stream_out), "read_stream fails before Bundle B mounted");

    // Mount Bundle B -> negative caches clear; external and stream now resolve!
    db.mount_bundle(bundle_b);
    SerializedFile* sfb = db.external(sfa1, 1);
    expect(sfb != nullptr, "cross-bundle external archive:/CAB-bbb/CAB-bbb resolves after mounting Bundle B");
    ObjectHandle cross_h = db.resolve(sfa1, {1, 200});
    expect(bool(cross_h), "cross-bundle PPtr (1, 200) resolves");
    unity::TextAsset decoded_b;
    expect(db.load(cross_h, decoded_b) && decoded_b.name == "SharedLore" && decoded_b.bytes == "Across bundles!",
           "cross-bundle TextAsset deserializes cleanly");

    auto stream_f = db.open_stream("archive:/CAB-bbb/CAB-bbb.resS");
    expect(stream_f != nullptr && stream_f->size() == ress_b.size(), "open_stream finds .resS in mounted Bundle B");
    expect(db.read_stream(sr, stream_out) && stream_out.size() == 4 &&
               stream_out[0] == 0x30 && stream_out[3] == 0x60,
           "read_stream reads exact slice from mounted Bundle B .resS");

    // Unmount Bundle B -> external and file lookups no longer see it; Bundle A stays valid.
    db.unmount_bundle(bundle_b, true);
    expect(db.file("CAB-bbb") == nullptr, "unmounted Bundle B file evicted from AssetDatabase");
    expect(db.external(sfa1, 1) == nullptr, "external_cache_ cleared after unmounting Bundle B");
    expect(db.open_stream("archive:/CAB-bbb/CAB-bbb.resS") == nullptr, "unmounted Bundle B stream no longer resolves");
    expect(db.file("CAB-aaa") == sfa1, "Bundle A remains mounted and readable after unmounting Bundle B");

    // Duplicate CAB mount rejection on AssetDatabase::mount_bundle.
    auto dup_a = Bundle::open(std::make_shared<MemoryFile>(
        build_unityfs_bundle({{"CAB-aaa", 4, sf_a_bytes}})));
    std::string conflict;
    expect(!db.mount_bundle(dup_a, &conflict) && conflict == "CAB-aaa",
           "AssetDatabase::mount_bundle rejects duplicate CAB-* entry before mutating active maps");
}

void test_stripped_version_0_0_0_fallback() {
    TypeTree t_text = make_text_asset_tree();
    TypeTree t_ab = make_asset_bundle_tree();

    MemFS fs;
    // Provide schema for 6000.0.61f1 ONLY (no 0.0.0.bin).
    fs.put("schemas/6000.0.61f1.bin", build_rtts_schema("6000.0.61f1", {t_text, t_ab}));
    // globalgamemanagers declares Unity version 6000.0.61f1.
    fs.put("data/globalgamemanagers", build_v22_file("6000.0.61f1", false, {}, {}));

    // Bundle contains a SerializedFile with enable_type_tree = false and stripped version "0.0.0"!
    unity::AssetBundle ab_meta;
    ab_meta.name = "stripped_bundle";
    ab_meta.container.push_back({"Assets/Data/Config.json", {0, 1, {0, 42}}});
    std::vector<uint8_t> sf_stripped = build_v22_file(
        "0.0.0", /*embed_trees=*/false, {t_text, t_ab},
        {{42, 0, encode_text_asset("Config", "{\"ok\":true}")},
         {1, 1, encode_asset_bundle(ab_meta)}});
    auto bundle = Bundle::open(std::make_shared<MemoryFile>(
        build_unityfs_bundle({{"CAB-stripped", 4, sf_stripped}}, "0.0.0")));
    expect(bundle != nullptr, "stripped-version bundle opens");

    AssetDatabase db(fs, "data", "schemas");
    db.mount_bundle(bundle);
    SerializedFile* sf = db.file("CAB-stripped");
    expect(sf != nullptr, "stripped 0.0.0 SerializedFile opens");
    if (!sf) return;
    expect_eq(sf->unity_version(), std::string("0.0.0"), "raw file version is 0.0.0");
    expect_eq(sf->effective_unity_version(), std::string("6000.0.61f1"),
              "effective_unity_version resolves stripped 0.0.0 file to globalgamemanagers 6000.0.61f1");
    expect(sf->schema() != nullptr && sf->schema()->unity_version() == "6000.0.61f1",
           "0.0.0 bundle file falls back to globalgamemanagers 6000.0.61f1 schema");
    expect(db.schemas().exact("6000.0.61f1"), "exact 6000.0.61f1 schema was loaded");

    unity::TextAsset cfg;
    expect(db.load(db.find(sf, 42), cfg) && cfg.name == "Config" && cfg.bytes == "{\"ok\":true}",
           "stripped 0.0.0 TextAsset deserializes using fallback schema");
    unity::AssetBundle ab;
    expect(db.load(db.find(sf, 1), ab) && ab.name == "stripped_bundle" && ab.container.size() == 1 &&
               ab.container[0].path == "Assets/Data/Config.json",
           "stripped 0.0.0 AssetBundle (class 142) deserializes using fallback schema");

    // Direct SerializedFile::open() effective_unity_version() edge cases:
    const std::string fb_u6 = "6000.0.61f1";
    const std::string fb_stripped = "0.0.0";
    // 1. Stripped 0.0.0 opened with fallback and no SchemaSet.
    {
        auto direct = SerializedFile::open(std::make_unique<MemoryFile>(sf_stripped), "CAB-direct-fb", nullptr,
                                           nullptr, &fb_u6);
        expect(direct != nullptr, "stripped 0.0.0 opens directly with fallback and null schemas");
        if (direct) {
            expect_eq(direct->unity_version(), std::string("0.0.0"), "direct fallback preserves raw 0.0.0");
            expect_eq(direct->effective_unity_version(), fb_u6,
                      "direct fallback populates effective_unity_version without schemas");
        }
    }
    // 2. Stripped 0.0.0 opened without fallback and without SchemaSet -> stays stripped.
    {
        auto no_fb = SerializedFile::open(std::make_unique<MemoryFile>(sf_stripped), "CAB-no-fb", nullptr);
        expect(no_fb != nullptr, "stripped 0.0.0 opens without fallback or schemas");
        if (no_fb) {
            expect_eq(no_fb->unity_version(), std::string("0.0.0"), "no-fallback raw version is 0.0.0");
            expect_eq(no_fb->effective_unity_version(), std::string("0.0.0"),
                      "no-fallback effective_unity_version remains 0.0.0");
            expect(SerializedFile::is_stripped_version(no_fb->effective_unity_version()),
                   "no-fallback effective_unity_version is still flagged stripped");
        }
    }
    // 3. Stripped 0.0.0 opened with a stripped fallback -> ignored, stays stripped.
    {
        auto stripped_fb = SerializedFile::open(std::make_unique<MemoryFile>(sf_stripped), "CAB-stripped-fb", nullptr,
                                                nullptr, &fb_stripped);
        expect(stripped_fb != nullptr, "stripped 0.0.0 opens with stripped fallback");
        if (stripped_fb) {
            expect_eq(stripped_fb->effective_unity_version(), std::string("0.0.0"),
                      "stripped fallback is ignored for effective_unity_version");
        }
    }
    // 4. Stripped 0.0.0 opened without explicit fallback, but with a SchemaSet that already loaded 6000.0.61f1.
    {
        auto from_schema = SerializedFile::open(std::make_unique<MemoryFile>(sf_stripped), "CAB-schema-fb",
                                                &db.schemas());
        expect(from_schema != nullptr, "stripped 0.0.0 opens with populated SchemaSet");
        if (from_schema) {
            expect_eq(from_schema->unity_version(), std::string("0.0.0"), "schema fallback preserves raw 0.0.0");
            expect_eq(from_schema->effective_unity_version(), fb_u6,
                      "schema fallback populates effective_unity_version from resolved schema");
        }
    }
    // 5. Non-stripped file ignores fallback_unity_version.
    {
        std::vector<uint8_t> sf_legacy = build_v22_file("2021.3.45f1", false, {}, {});
        auto non_stripped = SerializedFile::open(std::make_unique<MemoryFile>(sf_legacy), "legacy.assets", nullptr,
                                                 nullptr, &fb_u6);
        expect(non_stripped != nullptr, "non-stripped file opens with fallback");
        if (non_stripped) {
            expect_eq(non_stripped->unity_version(), std::string("2021.3.45f1"), "non-stripped raw version preserved");
            expect_eq(non_stripped->effective_unity_version(), std::string("2021.3.45f1"),
                      "non-stripped file ignores fallback_unity_version");
        }
    }
    // 6. Stripped 0.0.0 bundle file without globalgamemanagers falls back to non-stripped bundle revision.
    {
        MemFS no_ggm_fs;
        no_ggm_fs.put("schemas/6000.0.61f1.bin", build_rtts_schema("6000.0.61f1", {t_text, t_ab}));
        auto rev_bundle = Bundle::open(std::make_shared<MemoryFile>(
            build_unityfs_bundle({{"CAB-rev-fb", 4, sf_stripped}}, "6000.0.61f1")));
        expect(rev_bundle != nullptr, "bundle with non-stripped revision opens");
        AssetDatabase no_ggm_db(no_ggm_fs, "data", "schemas");
        no_ggm_db.mount_bundle(rev_bundle);
        SerializedFile* rev_sf = no_ggm_db.file("CAB-rev-fb");
        expect(rev_sf != nullptr, "stripped 0.0.0 file opens with bundle revision fallback");
        if (rev_sf) {
            expect_eq(rev_sf->unity_version(), std::string("0.0.0"), "bundle-rev fallback preserves raw 0.0.0");
            expect_eq(rev_sf->effective_unity_version(), std::string("6000.0.61f1"),
                      "bundle-rev fallback sets effective_unity_version to bundle revision");
        }
    }
}

void test_assetbundle_lookup_and_streamed_scene() {
    TypeTree t_text = make_text_asset_tree();
    TypeTree t_ab = make_asset_bundle_tree();

    // 1. Regular asset bundle with main asset, multiple paths, and sub-assets sharing a path.
    unity::AssetBundle ab_meta;
    ab_meta.name = "ui_assets";
    ab_meta.asset_bundle_name = "ui_assets";
    ab_meta.main_asset = {0, 1, {0, 10}};
    ab_meta.container.push_back({"Assets/UI/Atlas.png", {0, 2, {0, 10}}});
    ab_meta.container.push_back({"Assets/UI/Atlas.png", {0, 2, {0, 11}}});
    ab_meta.container.push_back({"Assets/Localization/EN/Dialog.txt", {2, 1, {0, 12}}});

    std::vector<uint8_t> sf_assets = build_v22_file(
        "6000.0.61f1", true, {t_text, t_ab},
        {{10, 0, encode_text_asset("AtlasMain", "tex")},
         {11, 0, encode_text_asset("AtlasSub", "sprite0")},
         {12, 0, encode_text_asset("Dialog", "hello")},
         {1, 1, encode_asset_bundle(ab_meta)}});
    auto b_assets = Bundle::open(std::make_shared<MemoryFile>(
        build_unityfs_bundle({{"CAB-ui", 4, sf_assets}})));

    MemFS fs;
    AssetDatabase db(fs, "data", "schemas");
    AssetBundle* ab = assets::mount_asset_bundle(b_assets, db, "ui_assets.bundle");
    expect(ab != nullptr, "mount_asset_bundle succeeds for asset bundle");
    if (!ab) return;

    expect(!ab->is_streamed_scene(), "asset bundle is_streamed_scene == false");
    auto names = ab->all_asset_names();
    expect_eq(names.size(), size_t(2), "all_asset_names deduplicates sub-asset paths");
    expect(ab->contains("assets/ui/atlas.png"), "contains matches case-insensitive full path");
    expect(ab->contains("Dialog.txt"), "contains matches filename");
    expect(ab->contains("dialog"), "contains matches stem");
    expect(ab->contains("EN/Dialog.txt"), "contains matches suffix");
    expect(!ab->contains("missing.txt"), "contains rejects missing asset");

    auto sub = ab->find_asset_handles("ASSETS/UI/ATLAS.PNG", db);
    expect_eq(sub.size(), size_t(2), "find_asset_handles returns main + sub-asset sharing container path");
    auto by_stem = ab->find_asset_handles("dialog", db);
    expect_eq(by_stem.size(), size_t(1), "find_asset_handles matches by stem");
    auto by_suffix = ab->find_asset_handles("en/dialog", db);
    expect_eq(by_suffix.size(), size_t(1), "find_asset_handles matches by suffix without extension");
    auto all = ab->find_asset_handles("", db);
    expect_eq(all.size(), size_t(3), "find_asset_handles(\"\") returns all container assets (LoadAllAssets)");
    expect(ab->main_asset_handle(db).path_id() == 10, "main_asset_handle resolves m_MainAsset");

    // 2. Streamed-scene AssetBundle with m_SceneHashes -> CAB-scene01.
    unity::AssetBundle sc_meta;
    sc_meta.name = "scene_dock";
    sc_meta.is_streamed_scene = true;
    sc_meta.container.push_back({"Assets/Scenes/World/DeepDock.unity", {0, 0, {0, 0}}});
    sc_meta.scene_hashes.push_back({"Assets/Scenes/World/DeepDock.unity", "CAB-scene01"});

    std::vector<uint8_t> sf_manifest = build_v22_file(
        "6000.0.61f1", true, {t_ab}, {{1, 0, encode_asset_bundle(sc_meta)}});
    std::vector<uint8_t> sf_scene = build_v22_file("6000.0.61f1", true, {}, {});
    auto b_scene = Bundle::open(std::make_shared<MemoryFile>(
        build_unityfs_bundle({{"CAB-manifest", 4, sf_manifest}, {"CAB-scene01", 4, sf_scene}})));

    AssetBundle* sab = assets::mount_asset_bundle(b_scene, db, "scene_dock.bundle");
    expect(sab != nullptr && sab->is_streamed_scene(), "streamed-scene bundle mounts cleanly");
    if (!sab) return;
    expect_eq(sab->all_scene_paths().size(), size_t(1), "GetAllScenePaths returns 1 scene");
    expect_eq(sab->all_asset_names().size(), size_t(0), "GetAllAssetNames empty on streamed-scene bundle");

    assets::StreamedSceneMatch m;
    expect(assets::find_streamed_scene("Assets/Scenes/World/DeepDock.unity", m) && m.file_name == "CAB-scene01",
           "streamed scene resolves by full path");
    expect(assets::find_streamed_scene("world/deepdock.unity", m) && m.file_name == "CAB-scene01",
           "streamed scene resolves by case-insensitive suffix");
    expect(assets::find_streamed_scene("DeepDock", m) && m.file_name == "CAB-scene01",
           "streamed scene resolves by short scene name");
    expect(!assets::find_streamed_scene("MissingScene", m), "missing streamed scene returns false");

    expect(player::can_streamed_level_be_loaded("DeepDock"),
           "Application.CanStreamedLevelBeLoaded sees mounted streamed-scene bundle");
    expect(player::can_streamed_level_be_loaded("World/DeepDock.unity"),
           "Application.CanStreamedLevelBeLoaded matches suffix");
    expect(!player::can_streamed_level_be_loaded("NotARealScene"),
           "Application.CanStreamedLevelBeLoaded rejects unknown scene");

    // 3. LoadSceneAsync immediately registers pending Scene handle so GetSceneAt(sceneCount - 1) works
    //    when allowSceneActivation = false (required by Unity Addressables SceneProvider).
    const int32_t before_count = player::scene_count();
    const int32_t before_loaded = player::loaded_scene_count();
    intptr_t op = player::queue_load_scene_async("DeepDock", -1, /*Additive=*/1, false);
    expect(op != 0, "queue_load_scene_async succeeds for mounted streamed-scene bundle");
    player::async_op_set_allow_activation(op, false);
    expect_eq(player::scene_count(), before_count + 1, "sceneCount increments immediately on LoadSceneAsync");
    expect_eq(player::loaded_scene_count(), before_loaded, "loadedSceneCount stays unchanged while pending");
    const int32_t pending_handle = player::scene_at(player::scene_count() - 1);
    expect(pending_handle > 0, "GetSceneAt(sceneCount - 1) returns valid pending Scene handle");
    const player::SceneRecord* rec = player::find_scene(pending_handle);
    expect(rec != nullptr && rec->name == "DeepDock" && rec->path == "Assets/Scenes/World/DeepDock.unity" &&
               !rec->loaded && rec->loading,
           "pending SceneRecord has valid name, path, loaded=false, loading=true");
    expect(!player::scene_is_loaded(pending_handle), "pending scene is not yet loaded");
    expect(!player::async_op_is_done(op), "async op is not done yet");

    // 4. AsyncOperation synchronous WaitForCompletion() (async_op_complete_now).
    auto payload = std::make_shared<int>(12345);
    intptr_t rop = player::queue_async_op_with_payload(payload);
    expect(rop != 0 && !player::async_op_is_done(rop), "payload async op starts pending");
    player::async_op_complete_now(rop);
    expect(player::async_op_is_done(rop), "async_op_complete_now marks isDone = true");
    expect_near(player::async_op_progress(rop), 1.0, 1e-6, "async_op_complete_now sets progress = 1.0f");
    auto got_payload = std::static_pointer_cast<int>(player::async_op_payload(rop));
    expect(got_payload && *got_payload == 12345, "payload survives synchronous completion");
    player::async_op_complete_now(rop);  // idempotent
    player::async_op_destroy(rop);

    // 5. Failed mount (missing class 142 AssetBundle manifest) leaves AssetDatabase clean.
    {
        std::vector<uint8_t> sf_no_manifest = build_v22_file(
            "6000.0.61f1", true, {t_text}, {{77, 0, encode_text_asset("Orphan", "no manifest")}});
        auto b_no_manifest = Bundle::open(std::make_shared<MemoryFile>(
            build_unityfs_bundle({{"CAB-nomanifest", 4, sf_no_manifest}})));
        AssetBundle* failed = assets::mount_asset_bundle(b_no_manifest, db, "no_manifest.bundle");
        expect(failed == nullptr, "bundle without class 142 manifest fails mount cleanly");
        expect(!db.has_file("CAB-nomanifest") && db.file("CAB-nomanifest") == nullptr,
               "failed manifest mount unmounts cleanly from AssetDatabase");
    }

    // 6. Ambiguous multi-scene bundle without m_SceneHashes refuses to silently pick candidates[0].
    {
        unity::AssetBundle amb_meta;
        amb_meta.name = "ambiguous_scenes";
        amb_meta.is_streamed_scene = true;
        amb_meta.container.push_back({"Assets/Scenes/Alpha.unity", {0, 0, {0, 0}}});
        amb_meta.container.push_back({"Assets/Scenes/Beta.unity", {0, 0, {0, 0}}});
        std::vector<uint8_t> sf_amb_manifest = build_v22_file(
            "6000.0.61f1", true, {t_ab}, {{1, 0, encode_asset_bundle(amb_meta)}});
        std::vector<uint8_t> sf_empty = build_v22_file("6000.0.61f1", true, {}, {});
        auto b_amb = Bundle::open(std::make_shared<MemoryFile>(
            build_unityfs_bundle({{"CAB-amb-m", 4, sf_amb_manifest},
                                  {"CAB-hash-1", 4, sf_empty},
                                  {"CAB-hash-2", 4, sf_empty}})));
        AssetBundle* amb_ab = assets::mount_asset_bundle(b_amb, db, "ambiguous.bundle");
        expect(amb_ab != nullptr, "ambiguous streamed-scene bundle mounts manifest");
        if (amb_ab) {
            expect_eq(amb_ab->scenes().size(), size_t(2), "ambiguous bundle records 2 declared scene entries");
            expect(amb_ab->scenes()[0].file_name.empty() && amb_ab->scenes()[1].file_name.empty(),
                   "ambiguous multi-scene bundle leaves unresolved file_name empty instead of picking candidates[0]");
            assets::StreamedSceneMatch am;
            expect(!assets::find_streamed_scene("Alpha", am) && !assets::find_streamed_scene("Beta", am),
                   "ambiguous scenes are not resolved by find_streamed_scene");
            assets::unload_asset_bundle(amb_ab, true, &db);
        }
    }

    // Cleanup mounted test bundles and pending op before runtime-opened tests.
    assets::unload_asset_bundle(sab, true, &db);
    assets::unload_asset_bundle(ab, true, &db);
    expect(!assets::find_streamed_scene("DeepDock", m), "unloaded streamed-scene bundle no longer resolves");
    // Drain the pending scene op cleanly (now that its bundle is unloaded, activation fails and removes the pending SceneRecord).
    player::async_op_set_allow_activation(op, true);
    player::tick_async_scene_ops_for_test("cleanup_failed_pending");
    expect(player::async_op_is_done(op), "failed pending scene op completes on tick");
    expect_eq(player::scene_count(), before_count,
              "failed streamed-scene activation removes pre-registered pending SceneRecord");
    expect(player::find_scene(pending_handle) == nullptr,
           "failed streamed-scene activation leaves no dangling SceneRecord");
    player::async_op_destroy(op);
}

// Helper to open global assets::db() against a tiny synthetic temp folder once so end-to-end
// runtime tests (assets::load, Unload(true)/(false), UnloadUnusedAssets, LoadSceneAsync activation)
// exercise the exact production AssetDatabase + Player pipeline.
struct TempRuntimeData {
    std::filesystem::path root;
    bool ok = false;

    TempRuntimeData() {
        namespace stdfs = std::filesystem;
        root = stdfs::temp_directory_path() / "radical_assetbundle_rt_test";
        std::error_code ec;
        stdfs::remove_all(root, ec);
        stdfs::create_directories(root / "data", ec);
        stdfs::create_directories(root / "schemas", ec);

        std::vector<uint8_t> ggm = build_v22_file("6000.0.61f1", true, {}, {});
        std::ofstream f_ggm(root / "data" / "globalgamemanagers", std::ios::binary);
        f_ggm.write(reinterpret_cast<const char*>(ggm.data()), static_cast<std::streamsize>(ggm.size()));
        f_ggm.close();

        std::vector<uint8_t> schema = build_rtts_schema("6000.0.61f1", {make_text_asset_tree(), make_asset_bundle_tree()});
        std::ofstream f_sch(root / "schemas" / "6000.0.61f1.bin", std::ios::binary);
        f_sch.write(reinterpret_cast<const char*>(schema.data()), static_cast<std::streamsize>(schema.size()));
        f_sch.close();

        ok = assets::open((root / "data").string(), (root / "schemas").string());
    }
    ~TempRuntimeData() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
};

void test_unload_true_false_duplicates_crc_and_retention(const std::filesystem::path& tmp_dir) {
    TypeTree t_text = make_text_asset_tree();
    TypeTree t_ab = make_asset_bundle_tree();

    // 1. Unload(true) actually retires persistent assets (including lazy >64 KiB TextAssets) BEFORE
    //    closing SerializedFiles, leaving no dangling handles or UAF.
    const std::string big_old(70 * 1024, 'A');
    unity::AssetBundle meta_u;
    meta_u.name = "retire_test";
    meta_u.container.push_back({"Assets/Text/Small.txt", {0, 1, {0, 101}}});
    meta_u.container.push_back({"Assets/Text/BigLazy.txt", {1, 1, {0, 102}}});
    std::vector<uint8_t> sf_u = build_v22_file(
        "6000.0.61f1", true, {t_text, t_ab},
        {{101, 0, encode_text_asset("Small", "tiny payload")},
         {102, 0, encode_text_asset("BigLazy", big_old)},
         {1, 1, encode_asset_bundle(meta_u)}});
    std::vector<uint8_t> bytes_u = build_unityfs_bundle({{"CAB-retire", 4, sf_u}});

    AssetBundle* ab_u = assets::load_asset_bundle_from_memory(bytes_u.data(), bytes_u.size());
    expect(ab_u != nullptr, "Unload(true) test bundle loads from memory");
    if (!ab_u) return;

    Object* small_obj = ab_u->load_asset("Small", nullptr);
    Object* big_obj = ab_u->load_asset("BigLazy", nullptr);
    expect(small_obj != nullptr && small_obj->persistent_asset, "Small TextAsset loaded as persistent_asset");
    expect(big_obj != nullptr && big_obj->persistent_asset && big_obj->class_id == ClassID::TextAsset,
           "BigLazy TextAsset loaded as persistent_asset");
    if (big_obj && big_obj->class_id == ClassID::TextAsset) {
        auto* ta = static_cast<TextAsset*>(big_obj);
        expect(ta->lazy_file != nullptr && ta->byte_size() == big_old.size(),
               "BigLazy TextAsset uses lazy_file backed by bundle SerializedFile");
    }
    const int32_t small_id = small_obj ? small_obj->instance_id : 0;
    const int32_t big_id = big_obj ? big_obj->instance_id : 0;
    expect(assets::has_handle(small_obj) && assets::has_handle(big_obj), "loaded bundle assets have origin handles");

    assets::unload_asset_bundle(ab_u, /*unload_all_loaded_objects=*/true);
    expect(find_object(small_id) == nullptr && find_object(big_id) == nullptr,
           "Unload(true) retires persistent assets loaded from the bundle");
    expect(assets::db().file("CAB-retire") == nullptr && !assets::db().has_file("CAB-retire"),
           "Unload(true) unmounts and closes bundle SerializedFile");

    // 2. Duplicate mount rejection:
    //    - identical bytes via LoadFromMemory fails cleanly (nullptr)
    //    - same file path & offset fails cleanly (nullptr), does NOT return existing instance
    //    - different file path with identical CAB-* fails cleanly (nullptr)
    //    - same file path with different offset: distinct CAB-* succeeds, identical CAB-* fails!
    AssetBundle* mem1 = assets::load_asset_bundle_from_memory(bytes_u.data(), bytes_u.size());
    expect(mem1 != nullptr, "first LoadFromMemory succeeds after previous Unload(true)");
    AssetBundle* mem2 = assets::load_asset_bundle_from_memory(bytes_u.data(), bytes_u.size());
    expect(mem2 == nullptr, "duplicate LoadFromMemory with identical CAB-* fails cleanly (returns nullptr)");
    assets::unload_asset_bundle(mem1, true);

    namespace stdfs = std::filesystem;
    const stdfs::path p_file_a = tmp_dir / "dup_a.bundle";
    const stdfs::path p_file_b = tmp_dir / "dup_b.bundle";
    const stdfs::path p_multi_off = tmp_dir / "multi_offset.bundle";
    {
        std::ofstream fa(p_file_a, std::ios::binary);
        fa.write(reinterpret_cast<const char*>(bytes_u.data()), static_cast<std::streamsize>(bytes_u.size()));
        std::ofstream fb(p_file_b, std::ios::binary);
        fb.write(reinterpret_cast<const char*>(bytes_u.data()), static_cast<std::streamsize>(bytes_u.size()));
    }
    // Pack two bundles in one file: offset 32 = CAB-off1, offset 32 + len1 + 16 = CAB-off2 (distinct CAB),
    // and offset 32 + len1 + 16 + len2 + 16 = CAB-off1 (duplicate CAB at a different offset!).
    std::vector<uint8_t> bytes_off1 = build_unityfs_bundle({{"CAB-off1", 4, sf_u}});
    std::vector<uint8_t> bytes_off2 = build_unityfs_bundle({{"CAB-off2", 4, sf_u}});
    const uint64_t off1 = 32;
    const uint64_t off2 = off1 + bytes_off1.size() + 16;
    const uint64_t off3 = off2 + bytes_off2.size() + 16;
    {
        std::ofstream fm(p_multi_off, std::ios::binary);
        std::vector<uint8_t> zeros(32, 0xAA);
        fm.write(reinterpret_cast<const char*>(zeros.data()), 32);
        fm.write(reinterpret_cast<const char*>(bytes_off1.data()), static_cast<std::streamsize>(bytes_off1.size()));
        fm.write(reinterpret_cast<const char*>(zeros.data()), 16);
        fm.write(reinterpret_cast<const char*>(bytes_off2.data()), static_cast<std::streamsize>(bytes_off2.size()));
        fm.write(reinterpret_cast<const char*>(zeros.data()), 16);
        fm.write(reinterpret_cast<const char*>(bytes_off1.data()), static_cast<std::streamsize>(bytes_off1.size()));
    }

    AssetBundle* f_a1 = assets::load_asset_bundle_from_file(p_file_a.string(), 0, 0);
    expect(f_a1 != nullptr, "first LoadFromFile(dup_a) succeeds");
    AssetBundle* f_a2 = assets::load_asset_bundle_from_file(p_file_a.string(), 0, 0);
    expect(f_a2 == nullptr, "second LoadFromFile(dup_a, same offset) returns nullptr (not existing)");
    AssetBundle* f_b = assets::load_asset_bundle_from_file(p_file_b.string(), 0, 0);
    expect(f_b == nullptr, "LoadFromFile(dup_b, different path with same CAB-*) returns nullptr");
    assets::unload_asset_bundle(f_a1, true);

    AssetBundle* mo1 = assets::load_asset_bundle_from_file(p_multi_off.string(), 0, off1);
    expect(mo1 != nullptr, "LoadFromFile(multi_offset, off1) loads CAB-off1");
    AssetBundle* mo2 = assets::load_asset_bundle_from_file(p_multi_off.string(), 0, off2);
    expect(mo2 != nullptr && mo2 != mo1, "LoadFromFile(multi_offset, off2) with distinct CAB-off2 succeeds");
    AssetBundle* mo3 = assets::load_asset_bundle_from_file(p_multi_off.string(), 0, off3);
    expect(mo3 == nullptr, "LoadFromFile(multi_offset, off3) with duplicate CAB-off1 fails cleanly");
    assets::unload_asset_bundle(mo1, true);
    assets::unload_asset_bundle(mo2, true);

    // 3. CRC32 check: matching uncompressed-stream CRC succeeds; mismatched CRC fails without mounting.
    {
        const uint32_t expected_crc = compute_ieee_crc32(sf_u);
        expect(expected_crc != 0, "synthetic bundle CRC32 is nonzero");
        AssetBundle* bad_crc = assets::load_asset_bundle_from_memory(bytes_u.data(), bytes_u.size(), expected_crc ^ 1u);
        expect(bad_crc == nullptr, "LoadFromMemory rejects mismatched CRC32");
        expect(!assets::db().has_file("CAB-retire"), "CRC32 rejection leaves AssetDatabase unmounted");
        AssetBundle* good_crc = assets::load_asset_bundle_from_memory(bytes_u.data(), bytes_u.size(), expected_crc);
        expect(good_crc != nullptr, "LoadFromMemory accepts matching uncompressed-stream CRC32");
        assets::unload_asset_bundle(good_crc, true);
    }

    // 4. Unload(false) removes CAB-* from all active lookup maps immediately while retaining backing
    //    storage for already-loaded objects, so reloading the same CAB-* sees the NEW bytes without UAF!
    {
        const std::string v1_big(70 * 1024, 'V');
        const std::string v2_big(70 * 1024, 'W');
        unity::AssetBundle meta_v1;
        meta_v1.name = "reload_v1";
        meta_v1.container.push_back({"Assets/Text/Payload.txt", {0, 1, {0, 201}}});
        std::vector<uint8_t> sf_v1 = build_v22_file(
            "6000.0.61f1", true, {t_text, t_ab},
            {{201, 0, encode_text_asset("Payload", v1_big)}, {1, 1, encode_asset_bundle(meta_v1)}});
        std::vector<uint8_t> ress_v1 = {1, 2, 3, 4};
        std::vector<uint8_t> b_v1 = build_unityfs_bundle({{"CAB-reload", 4, sf_v1}, {"CAB-reload.resS", 0, ress_v1}});

        unity::AssetBundle meta_v2;
        meta_v2.name = "reload_v2";
        meta_v2.container.push_back({"Assets/Text/Payload.txt", {0, 1, {0, 201}}});
        std::vector<uint8_t> sf_v2 = build_v22_file(
            "6000.0.61f1", true, {t_text, t_ab},
            {{201, 0, encode_text_asset("Payload", v2_big)}, {1, 1, encode_asset_bundle(meta_v2)}});
        std::vector<uint8_t> ress_v2 = {9, 8, 7, 6, 5};
        std::vector<uint8_t> b_v2 = build_unityfs_bundle({{"CAB-reload", 4, sf_v2}, {"CAB-reload.resS", 0, ress_v2}});

        AssetBundle* ab1 = assets::load_asset_bundle_from_memory(b_v1.data(), b_v1.size());
        expect(ab1 != nullptr, "Unload(false) v1 bundle mounts");
        auto* ta1 = fast_object_cast<TextAsset>(ab1 ? ab1->load_asset("Payload", nullptr) : nullptr);
        expect(ta1 != nullptr && ta1->lazy_file != nullptr, "v1 lazy TextAsset loaded");
        const int32_t ta1_id = ta1 ? ta1->instance_id : 0;

        // Open the stream once so streams_ is populated before Unload(false).
        std::vector<uint8_t> sbuf;
        expect(assets::db().read_stream({"archive:/CAB-reload/CAB-reload.resS", 0, 4}, sbuf) && sbuf == ress_v1,
               "v1 stream reads cleanly before Unload(false)");

        assets::unload_asset_bundle(ab1, /*unload_all_loaded_objects=*/false);
        expect(!assets::db().has_file("CAB-reload") && assets::db().file("CAB-reload") == nullptr,
               "Unload(false) removes CAB-reload from active file()/has_file() immediately");
        expect(assets::db().open_stream("archive:/CAB-reload/CAB-reload.resS") == nullptr,
               "Unload(false) removes CAB-reload.resS from active open_stream() immediately");
        expect(find_object(ta1_id) == ta1 && ta1 && !ta1->is_destroyed(),
               "Unload(false) keeps existing loaded TextAsset alive");
        char probe1[4] = {};
        expect(ta1 && ta1->read_slice(0, probe1, 4) && std::memcmp(probe1, "VVVV", 4) == 0,
               "existing lazy TextAsset still reads v1 bytes cleanly after Unload(false)");

        // Reload the SAME CAB-reload with NEW bytes!
        AssetBundle* ab2 = assets::load_asset_bundle_from_memory(b_v2.data(), b_v2.size());
        expect(ab2 != nullptr, "reloading same CAB-reload after Unload(false) mounts cleanly");
        auto* ta2 = fast_object_cast<TextAsset>(ab2 ? ab2->load_asset("Payload", nullptr) : nullptr);
        expect(ta2 != nullptr && ta2 != ta1, "reloaded bundle loads distinct TextAsset object");
        char probe2[4] = {};
        expect(ta2 && ta2->read_slice(0, probe2, 4) && std::memcmp(probe2, "WWWW", 4) == 0,
               "reloaded bundle reads NEW v2 bytes");
        expect(ta1 && ta1->read_slice(0, probe1, 4) && std::memcmp(probe1, "VVVV", 4) == 0,
               "old v1 lazy TextAsset still reads OLD v1 bytes alongside reloaded v2");
        expect(assets::db().read_stream({"archive:/CAB-reload/CAB-reload.resS", 0, 5}, sbuf) && sbuf == ress_v2,
               "reloaded bundle stream resolves NEW v2 .resS bytes");

        assets::unload_asset_bundle(ab2, true);
        if (Object* leftover = find_object(ta1_id)) player::retire_assets_batch({leftover});
    }

    // 5. AsyncOperation loaded-asset retention across UnloadUnusedAssets!
    {
        AssetBundle* ab_r = assets::load_asset_bundle_from_memory(bytes_u.data(), bytes_u.size());
        expect(ab_r != nullptr, "retention test bundle loads");
        Object* asset = ab_r ? ab_r->load_asset("Small", nullptr) : nullptr;
        expect(asset != nullptr && asset->persistent_asset, "retention target loaded as persistent_asset");
        const int32_t asset_id = asset ? asset->instance_id : 0;

        auto payload = std::make_shared<int>(asset_id);
        intptr_t op = player::queue_async_op_with_payload(payload, {asset_id});
        player::unload_unused_assets("assetbundle_test_pending");
        expect(find_object(asset_id) == asset && !asset->is_destroyed(),
               "pending AsyncOperation retains loaded asset across UnloadUnusedAssets");

        player::async_op_complete_now(op);
        player::unload_unused_assets("assetbundle_test_completed");
        expect(find_object(asset_id) == asset && !asset->is_destroyed(),
               "completed (not-yet-finalized) AsyncOperation retains loaded asset across UnloadUnusedAssets");

        player::async_op_destroy(op);
        player::unload_unused_assets("assetbundle_test_destroyed");
        expect(find_object(asset_id) == nullptr,
               "after AsyncOperation is destroyed, unreferenced asset is reclaimed by UnloadUnusedAssets");

        assets::unload_asset_bundle(ab_r, true);
    }
}

// Reentrant AsyncOperation completion observer state.
struct ReentrantTestState {
    intptr_t op_a = 0;
    intptr_t op_b = 0;
    intptr_t op_c = 0;
    std::vector<intptr_t> order;
};
ReentrantTestState g_reentrant;

void reentrant_completed_observer(intptr_t op_id) {
    g_reentrant.order.push_back(op_id);
    if (op_id == g_reentrant.op_a) {
        // Synchronously complete op_b AND enqueue a brand-new op_c inside op_a's completed callback!
        player::async_op_complete_now(g_reentrant.op_b);
        g_reentrant.op_c = player::queue_resource_request();
    }
}

void test_streamed_scene_activation_and_reentrant_async_ops() {
    TypeTree t_ab = make_asset_bundle_tree();

    // Build two streamed-scene AssetBundles with real GameObjects inside their scene SerializedFiles.
    unity::AssetBundle sc1_meta;
    sc1_meta.name = "scene_moss";
    sc1_meta.is_streamed_scene = true;
    sc1_meta.container.push_back({"Assets/Scenes/MossGrotto.unity", {0, 0, {0, 0}}});
    sc1_meta.scene_hashes.push_back({"Assets/Scenes/MossGrotto.unity", "CAB-moss-scene"});
    std::vector<uint8_t> sf_sc1_m = build_v22_file("6000.0.61f1", true, {t_ab}, {{1, 0, encode_asset_bundle(sc1_meta)}});
    std::vector<uint8_t> sf_sc1_s = build_scene_serialized_file("MossRoot");
    std::vector<uint8_t> b_sc1 = build_unityfs_bundle({{"CAB-moss-m", 4, sf_sc1_m}, {"CAB-moss-scene", 4, sf_sc1_s}});

    unity::AssetBundle sc2_meta;
    sc2_meta.name = "scene_bell";
    sc2_meta.is_streamed_scene = true;
    sc2_meta.container.push_back({"Assets/Scenes/Bellhart.unity", {0, 0, {0, 0}}});
    sc2_meta.scene_hashes.push_back({"Assets/Scenes/Bellhart.unity", "CAB-bell-scene"});
    std::vector<uint8_t> sf_sc2_m = build_v22_file("6000.0.61f1", true, {t_ab}, {{1, 0, encode_asset_bundle(sc2_meta)}});
    std::vector<uint8_t> sf_sc2_s = build_scene_serialized_file("BellRoot");
    std::vector<uint8_t> b_sc2 = build_unityfs_bundle({{"CAB-bell-m", 4, sf_sc2_m}, {"CAB-bell-scene", 4, sf_sc2_s}});

    AssetBundle* ab1 = assets::load_asset_bundle_from_memory(b_sc1.data(), b_sc1.size());
    AssetBundle* ab2 = assets::load_asset_bundle_from_memory(b_sc2.data(), b_sc2.size());
    expect(ab1 != nullptr && ab2 != nullptr, "streamed-scene bundles MossGrotto and Bellhart mount");
    if (!ab1 || !ab2) return;

    // 1. Seed a boot scene, then Additive LoadSceneAsync with allowSceneActivation = false -> true,
    //    verifying in-place promotion of the pre-registered pending Scene handle!
    const int32_t boot_handle = player::add_empty_scene_for_test("BootScene");
    expect(player::scene_is_loaded(boot_handle), "BootScene is loaded");

    const int32_t count_before = player::scene_count();
    intptr_t op1 = player::queue_load_scene_async("MossGrotto", -1, /*Additive=*/1, false);
    expect(op1 != 0, "queue_load_scene_async(MossGrotto, Additive) succeeds");
    player::async_op_set_allow_activation(op1, false);
    expect_eq(player::scene_count(), count_before + 1, "pending MossGrotto increments scene_count immediately");
    const int32_t moss_handle = player::scene_at(player::scene_count() - 1);
    expect(moss_handle > 0 && moss_handle != boot_handle, "captured pending MossGrotto handle");

    // First tick with allowSceneActivation = false: held at 0.9, still loading=true, loaded=false.
    player::tick_async_scene_ops_for_test("hold_at_0_9");
    expect(!player::async_op_is_done(op1), "op1 remains pending while allowSceneActivation == false");
    expect_near(player::async_op_progress(op1), 0.9, 1e-5, "op1 reaches progress 0.9 when held at head");
    const player::SceneRecord* held = player::find_scene(moss_handle);
    expect(held != nullptr && !held->loaded && held->loading, "pending SceneRecord stays loading while held");

    // Enable activation -> next tick promotes `moss_handle` IN PLACE!
    player::async_op_set_allow_activation(op1, true);
    player::tick_async_scene_ops_for_test("activate_moss");
    expect(player::async_op_is_done(op1), "op1 completes on activation tick");
    expect_near(player::async_op_progress(op1), 1.0, 1e-5, "op1 progress reaches 1.0");
    expect_eq(player::scene_count(), count_before + 1, "in-place promotion does not duplicate SceneRecord");
    const player::SceneRecord* promoted = player::find_scene(moss_handle);
    expect(promoted != nullptr && promoted->loaded && !promoted->loading && promoted->name == "MossGrotto",
           "captured pending handle promoted in place to loaded=true, loading=false");
    auto moss_roots = player::scene_root_game_objects(moss_handle);
    expect(moss_roots.size() == 1 && moss_roots[0]->name == "MossRoot",
           "activated streamed scene populated its GameObjects under the promoted handle");
    expect(player::scene_is_loaded(boot_handle), "Additive transition keeps BootScene loaded");
    player::async_op_destroy(op1);

    // 2. Single transition to Bellhart: unloads BootScene & MossGrotto, promotes Bellhart handle,
    //    and makes Bellhart the active scene!
    intptr_t op2 = player::queue_load_scene_async("Assets/Scenes/Bellhart.unity", -1, /*Single=*/0, false);
    expect(op2 != 0, "queue_load_scene_async(Bellhart, Single) succeeds");
    const int32_t bell_handle = player::scene_at(player::scene_count() - 1);
    player::tick_async_scene_ops_for_test("activate_bell_single");
    expect(player::async_op_is_done(op2), "Single streamed-scene op completes");
    expect(!player::scene_is_loaded(boot_handle) && !player::scene_is_loaded(moss_handle),
           "Single transition unloads previous scenes");
    expect(player::scene_is_loaded(bell_handle) && player::active_scene_handle() == bell_handle,
           "Single transition promotes Bellhart handle and makes it active");
    auto bell_roots = player::scene_root_game_objects(bell_handle);
    expect(bell_roots.size() == 1 && bell_roots[0]->name == "BellRoot",
           "Single streamed scene populated BellRoot GameObject");
    player::async_op_destroy(op2);

    // Cleanup Bellhart scene & bundles.
    player::unload_scene_runtime(bell_handle);
    assets::unload_asset_bundle(ab1, true);
    assets::unload_asset_bundle(ab2, true);

    // 3. Reentrant AsyncOperation completion callback:
    //    Queue opA and opB; opA's completed callback synchronously completes opB AND enqueues opC.
    //    Verify opC does NOT run in the same tick (waits for the next tick)!
    g_reentrant = {};
    g_reentrant.op_a = player::queue_resource_request();
    g_reentrant.op_b = player::queue_resource_request();
    player::set_async_op_completed_observer_for_test(reentrant_completed_observer);
    player::tick_async_scene_ops_for_test("reentrant_tick_1");
    expect(player::async_op_is_done(g_reentrant.op_a), "reentrant tick 1 completes opA");
    expect(player::async_op_is_done(g_reentrant.op_b), "reentrant tick 1 completes opB synchronously inside opA");
    expect(g_reentrant.op_c != 0 && !player::async_op_is_done(g_reentrant.op_c),
           "opC enqueued inside opA's completed callback waits for next tick");
    expect(g_reentrant.order.size() == 2 && g_reentrant.order[0] == g_reentrant.op_a &&
               g_reentrant.order[1] == g_reentrant.op_b,
           "completion order is strictly [opA, opB] in tick 1");

    player::tick_async_scene_ops_for_test("reentrant_tick_2");
    expect(player::async_op_is_done(g_reentrant.op_c), "opC completes cleanly on tick 2");
    expect(g_reentrant.order.size() == 3 && g_reentrant.order[2] == g_reentrant.op_c,
           "opC completed exactly once on tick 2");

    player::set_async_op_completed_observer_for_test(nullptr);
    player::async_op_destroy(g_reentrant.op_a);
    player::async_op_destroy(g_reentrant.op_b);
    player::async_op_destroy(g_reentrant.op_c);
}

int g_pending_unload_events = 0;
void count_scene_unloaded_for_test(int32_t) { ++g_pending_unload_events; }

void test_round2_regressions() {
    TypeTree t_text = make_text_asset_tree();
    TypeTree t_tex = make_texture2d_tree();
    TypeTree t_ab = make_asset_bundle_tree();

    // --- Regression 1: AssetBundle DestroyImmediate / on_retire cleanup ---
    {
        unity::AssetBundle meta;
        meta.name = "destroy_guard_bundle";
        meta.container.push_back({"Assets/Text/Note.txt", {0, 1, {0, 301}}});
        std::vector<uint8_t> sf = build_v22_file(
            "6000.0.61f1", true, {t_text, t_ab},
            {{301, 0, encode_text_asset("Note", "hello")}, {1, 1, encode_asset_bundle(meta)}});
        std::vector<uint8_t> bytes = build_unityfs_bundle({{"CAB-dest-guard", 4, sf}});

        AssetBundle* ab = assets::load_asset_bundle_from_memory(bytes.data(), bytes.size());
        expect(ab != nullptr && ab->persistent_asset, "AssetBundle is marked persistent_asset");
        if (ab) {
            // Ordinary DestroyImmediate(bundle, false) must reject persistent AssetBundle.
            player::destroy_immediate(ab, /*allow_destroying_assets=*/false);
            expect(!ab->is_destroyed(), "DestroyImmediate(bundle, false) rejects persistent AssetBundle");
            auto loaded = assets::all_loaded_asset_bundles();
            expect(std::find(loaded.begin(), loaded.end(), ab) != loaded.end(),
                   "AssetBundle remains in all_loaded_asset_bundles() after rejected DestroyImmediate");
            expect(assets::db().has_file("CAB-dest-guard"), "AssetBundle remains mounted after rejected DestroyImmediate");

            // DestroyImmediate(bundle, true) must unregister and unmount cleanly (no dangling pointers).
            player::destroy_immediate(ab, /*allow_destroying_assets=*/true);
            loaded = assets::all_loaded_asset_bundles();
            expect(std::find(loaded.begin(), loaded.end(), ab) == loaded.end(),
                   "DestroyImmediate(bundle, true) unregisters AssetBundle via on_retire()");
            expect(!assets::db().has_file("CAB-dest-guard"),
                   "DestroyImmediate(bundle, true) unmounts CAB-dest-guard cleanly");
            expect_eq(assets::db().retired_bundle_count(), size_t(0),
                      "DestroyImmediate(bundle, true) with no loaded assets leaves 0 retired bundles");
        }

        // Reload succeeds cleanly, and direct retire_object(ab) also unregisters and unmounts.
        AssetBundle* ab2 = assets::load_asset_bundle_from_memory(bytes.data(), bytes.size());
        expect(ab2 != nullptr, "reloading bundle after DestroyImmediate(bundle, true) succeeds");
        if (ab2) {
            retire_object(ab2);
            auto loaded = assets::all_loaded_asset_bundles();
            expect(std::find(loaded.begin(), loaded.end(), ab2) == loaded.end(),
                   "direct retire_object(bundle) unregisters AssetBundle");
            expect(!assets::db().has_file("CAB-dest-guard"),
                   "direct retire_object(bundle) unmounts CAB-dest-guard");
            flush_graveyard();
        }
    }

    // --- Regression 2: Deferred streamed Texture2D (.resS) across Unload(false) & same-CAB reload ---
    {
        const std::vector<uint8_t> pixels_a = {
            0x11, 0x22, 0x33, 0xFF, 0x44, 0x55, 0x66, 0xFF,
            0x77, 0x88, 0x99, 0xFF, 0xAA, 0xBB, 0xCC, 0xFF,
        };
        const std::vector<uint8_t> pixels_b = {
            0xFE, 0xDC, 0xBA, 0xFF, 0x98, 0x76, 0x54, 0xFF,
            0x32, 0x10, 0x0F, 0xFF, 0xEE, 0xDD, 0xCC, 0xFF,
        };
        auto make_tex_bundle = [&](const std::string& bundle_name, const std::vector<uint8_t>& pix) {
            unity::AssetBundle meta;
            meta.name = bundle_name;
            meta.container.push_back({"Assets/Tex/Icon.png", {0, 1, {0, 401}}});
            std::vector<uint8_t> sf = build_v22_file(
                "6000.0.61f1", true, {t_tex, t_ab},
                {{401, 0, encode_streamed_texture2d("Icon", 2, 2, "archive:/CAB-tex/CAB-tex.resS", 0, pix.size())},
                 {1, 1, encode_asset_bundle(meta)}});
            return build_unityfs_bundle({{"CAB-tex", 4, sf}, {"CAB-tex.resS", 0, pix}});
        };

        std::vector<uint8_t> bytes_a = make_tex_bundle("tex_gen_a", pixels_a);
        std::vector<uint8_t> bytes_b = make_tex_bundle("tex_gen_b", pixels_b);

        // (a) Deferred Texture2D pixel read succeeds AFTER Unload(false).
        AssetBundle* ab_a = assets::load_asset_bundle_from_memory(bytes_a.data(), bytes_a.size());
        expect(ab_a != nullptr, "streamed Texture2D bundle A mounts");
        auto* tex_a = fast_object_cast<render::Texture2D>(ab_a ? ab_a->load_asset("Icon", nullptr) : nullptr);
        expect(tex_a != nullptr && !tex_a->source_loaded, "Texture2D A loads deferred (source_loaded == false)");
        assets::unload_asset_bundle(ab_a, /*unload_all_loaded_objects=*/false);
        expect_eq(assets::db().retired_bundle_count(), size_t(1),
                  "retired_bundle_count == 1 while deferred Texture2D A survives Unload(false)");
        expect(assets::db().open_stream("archive:/CAB-tex/CAB-tex.resS") == nullptr,
               "active open_stream() no longer sees retired CAB-tex.resS");
        if (tex_a) {
            tex_a->load_source();
            expect(tex_a->source_loaded && tex_a->pixels == pixels_a,
                   "deferred Texture2D A reads exact .resS pixel bytes after Unload(false)");
            player::retire_assets_batch({tex_a});
        }
        expect_eq(assets::db().retired_bundle_count(), size_t(0),
                  "retired_bundle_count returns to 0 after Texture2D A is retired");

        // (b) Deferred Texture2D A after Unload(false) + replacement bundle B at SAME CAB-tex / CAB-tex.resS:
        //     A reads A's bytes and B reads B's bytes!
        AssetBundle* ab_a2 = assets::load_asset_bundle_from_memory(bytes_a.data(), bytes_a.size());
        auto* tex_a2 = fast_object_cast<render::Texture2D>(ab_a2 ? ab_a2->load_asset("Icon", nullptr) : nullptr);
        expect(tex_a2 != nullptr && !tex_a2->source_loaded, "Texture2D A2 loads deferred");
        assets::unload_asset_bundle(ab_a2, /*unload_all_loaded_objects=*/false);
        expect_eq(assets::db().retired_bundle_count(), size_t(1),
                  "retired_bundle_count == 1 while Texture2D A2 survives");

        AssetBundle* ab_b2 = assets::load_asset_bundle_from_memory(bytes_b.data(), bytes_b.size());
        expect(ab_b2 != nullptr, "replacement bundle B mounts cleanly at same CAB-tex / CAB-tex.resS");
        auto* tex_b2 = fast_object_cast<render::Texture2D>(ab_b2 ? ab_b2->load_asset("Icon", nullptr) : nullptr);
        expect(tex_b2 != nullptr && tex_b2 != tex_a2 && !tex_b2->source_loaded,
               "Texture2D B2 loads deferred as distinct object");

        if (tex_a2 && tex_b2) {
            tex_a2->load_source();
            tex_b2->load_source();
            expect(tex_a2->pixels == pixels_a,
                   "Texture2D A2 reads bundle A's .resS bytes even after bundle B replaced CAB-tex");
            expect(tex_b2->pixels == pixels_b,
                   "Texture2D B2 reads bundle B's .resS bytes");
        }
        if (tex_a2) player::retire_assets_batch({tex_a2});
        expect_eq(assets::db().retired_bundle_count(), size_t(0),
                  "retiring Texture2D A2 reclaims retired bundle A while bundle B remains active");
        assets::unload_asset_bundle(ab_b2, true);
    }

    // --- Regression 3: Repeated empty LoadFromMemory + Unload(false) cycles do not leak retired bundles ---
    {
        unity::AssetBundle meta;
        meta.name = "cycle_bundle";
        meta.container.push_back({"Assets/Text/Cycle.txt", {0, 1, {0, 501}}});
        std::vector<uint8_t> sf = build_v22_file(
            "6000.0.61f1", true, {t_text, t_ab},
            {{501, 0, encode_text_asset("Cycle", "payload")}, {1, 1, encode_asset_bundle(meta)}});
        std::vector<uint8_t> bytes = build_unityfs_bundle({{"CAB-cycle", 4, sf}});

        expect_eq(assets::db().retired_bundle_count(), size_t(0), "retired_bundle_count starts at 0");
        bool all_cycles_clean = true;
        for (int i = 0; i < 10; ++i) {
            AssetBundle* ab = assets::load_asset_bundle_from_memory(bytes.data(), bytes.size());
            if (!ab) { all_cycles_clean = false; break; }
            assets::unload_asset_bundle(ab, /*unload_all_loaded_objects=*/false);
            if (assets::db().retired_bundle_count() != 0) { all_cycles_clean = false; break; }
        }
        expect(all_cycles_clean, "10 cycles of LoadFromMemory + Unload(false) with no loaded assets keep retired_bundle_count == 0");

        // With a surviving asset: retired_bundle_count == 1 until asset is retired, then back to 0.
        AssetBundle* ab = assets::load_asset_bundle_from_memory(bytes.data(), bytes.size());
        auto* ta = fast_object_cast<TextAsset>(ab ? ab->load_asset("Cycle", nullptr) : nullptr);
        expect(ta != nullptr, "Cycle TextAsset loaded");
        assets::unload_asset_bundle(ab, /*unload_all_loaded_objects=*/false);
        expect_eq(assets::db().retired_bundle_count(), size_t(1),
                  "retired_bundle_count == 1 while Cycle TextAsset is alive");
        expect(ta && ta->bytes == "payload", "Cycle TextAsset remains readable after Unload(false)");
        if (ta) player::destroy_immediate(ta, /*allow_destroying_assets=*/true);
        expect_eq(assets::db().retired_bundle_count(), size_t(0),
                  "retired_bundle_count drops to 0 once surviving Cycle TextAsset is destroyed");
    }

    // --- Regression 4: Pending LoadSceneAsync cannot be synchronously or asynchronously unloaded ---
    {
        unity::AssetBundle sc_meta;
        sc_meta.name = "scene_pending_guard";
        sc_meta.is_streamed_scene = true;
        sc_meta.container.push_back({"Assets/Scenes/PendingRoom.unity", {0, 0, {0, 0}}});
        sc_meta.scene_hashes.push_back({"Assets/Scenes/PendingRoom.unity", "CAB-pending-scene"});
        std::vector<uint8_t> sf_m = build_v22_file("6000.0.61f1", true, {t_ab}, {{1, 0, encode_asset_bundle(sc_meta)}});
        std::vector<uint8_t> sf_s = build_scene_serialized_file("PendingRoomRoot");
        std::vector<uint8_t> b_sc = build_unityfs_bundle({{"CAB-pending-m", 4, sf_m}, {"CAB-pending-scene", 4, sf_s}});

        AssetBundle* ab = assets::load_asset_bundle_from_memory(b_sc.data(), b_sc.size());
        expect(ab != nullptr, "PendingRoom streamed-scene bundle mounts");
        const int32_t base_scene = player::add_empty_scene_for_test("BaseScene");
        const int32_t count_before = player::scene_count();

        intptr_t op = player::queue_load_scene_async("PendingRoom", -1, /*Additive=*/1, false);
        expect(op != 0, "queue_load_scene_async(PendingRoom) succeeds");
        player::async_op_set_allow_activation(op, false);
        const int32_t pending_h = player::scene_at(player::scene_count() - 1);
        expect(pending_h > 0 && !player::scene_is_loaded(pending_h), "PendingRoom handle is pending (!loaded)");

        g_pending_unload_events = 0;
        player::set_scene_unloaded_observer_for_test(count_scene_unloaded_for_test);

        // Unloading by handle, async handle, name, or path must all fail cleanly with 0 sceneUnloaded events.
        expect(!player::unload_scene_runtime(pending_h),
               "synchronous unload_scene_runtime rejects pending scene handle");
        expect(player::queue_unload_scene_async(pending_h) == 0,
               "queue_unload_scene_async rejects pending scene handle");
        expect(player::scene_handle_by_name_or_index("PendingRoom", -1) == 0,
               "scene_handle_by_name_or_index skips pending scene by name");
        expect(player::scene_handle_by_name_or_index("Assets/Scenes/PendingRoom.unity", -1) == 0,
               "scene_handle_by_name_or_index skips pending scene by path");
        expect_eq(g_pending_unload_events, 0, "rejected pending-scene unloads emit zero sceneUnloaded events");
        expect_eq(player::scene_count(), count_before + 1, "pending SceneRecord remains intact in g_scenes");
        const player::SceneRecord* still_pending = player::find_scene(pending_h);
        expect(still_pending != nullptr && !still_pending->loaded && still_pending->loading,
               "pending SceneRecord retains handle and loading=true state");

        // Subsequent activation promotes the EXACT original pending handle cleanly with no duplicate record.
        player::async_op_set_allow_activation(op, true);
        player::tick_async_scene_ops_for_test("activate_pending_room");
        expect(player::async_op_is_done(op), "PendingRoom activates cleanly");
        expect_eq(player::scene_count(), count_before + 1, "activation promotes pending record in place (no duplicate)");
        const player::SceneRecord* loaded_rec = player::find_scene(pending_h);
        expect(loaded_rec != nullptr && loaded_rec->loaded && !loaded_rec->loading,
               "exact original pending handle promoted to loaded=true, loading=false");
        auto roots = player::scene_root_game_objects(pending_h);
        expect(roots.size() == 1 && roots[0]->name == "PendingRoomRoot",
               "activated PendingRoom populated PendingRoomRoot under original handle");

        player::set_scene_unloaded_observer_for_test(nullptr);
        player::unload_scene_runtime(pending_h);
        player::unload_scene_runtime(base_scene);
        player::async_op_destroy(op);
        assets::unload_asset_bundle(ab, true);
    }
}

int g_r3_scene_loaded_events = 0;
void count_r3_scene_loaded(int32_t) { ++g_r3_scene_loaded_events; }

AssetBundle* g_r4_reentrant_unload_bundle = nullptr;
int g_r4_scene_unloaded_fired = 0;
void r4_reentrant_unload_on_scene_unloaded(int32_t) {
    ++g_r4_scene_unloaded_fired;
    if (AssetBundle* ab = g_r4_reentrant_unload_bundle) {
        g_r4_reentrant_unload_bundle = nullptr;
        assets::unload_asset_bundle(ab, /*unload_all_loaded_objects=*/true);
    }
}

AssetBundle* g_r5_mid_unload_bundle = nullptr;
bool g_r5_mid_callback_ran = false;
bool g_r5_unmounted_immediately = false;
size_t g_r5_retired_while_pinned = 0;
void r5_unload_bundle_mid_scene_load() {
    g_r5_mid_callback_ran = true;
    if (AssetBundle* ab = g_r5_mid_unload_bundle) {
        g_r5_mid_unload_bundle = nullptr;
        assets::unload_asset_bundle(ab, /*unload_all_loaded_objects=*/true);
        g_r5_unmounted_immediately = !assets::db().has_file("CAB-mid-scene");
        g_r5_retired_while_pinned = assets::db().retired_bundle_count();
    }
}

void test_round3_regressions() {
    TypeTree t_text = make_text_asset_tree();
    TypeTree t_ab = make_asset_bundle_tree();
    TypeTree t_shader = make_shader_stub_tree();

    // --- Regression 1: Pending shader warmup & Shader.Find file index purged on Unload(true) ---
    {
        unity::AssetBundle sh_meta;
        sh_meta.name = "shader_warmup_bundle";
        sh_meta.container.push_back({"Assets/Shaders/BundleTest.shader", {0, 1, {0, 601}}});
        std::vector<uint8_t> sf_sh = build_v22_file(
            "6000.0.61f1", true, {t_shader, t_ab},
            {{601, 0, encode_shader_stub("BundleTestShader")}, {1, 1, encode_asset_bundle(sh_meta)}});
        std::vector<uint8_t> bytes_sh = build_unityfs_bundle({{"CAB-shader-warm", 4, sf_sh}});

        AssetBundle* ab = assets::load_asset_bundle_from_memory(bytes_sh.data(), bytes_sh.size());
        expect(ab != nullptr && ab->main_file() != nullptr, "shader warmup test bundle mounts");
        if (ab && ab->main_file()) {
            ObjectHandle sh_h = assets::db().find(ab->main_file(), 601);
            expect(bool(sh_h), "found synthetic Shader handle in bundle");
            render::register_discovered_shader(ObjectRef::from(sh_h));
            expect(render::pending_discovered_shader_count_for_test() >= 1,
                   "register_discovered_shader queued bundle Shader for warmup");
            // Populate Shader.Find file index while the bundle is mounted.
            expect(render::find_shader("NonExistentProbeShader") == nullptr,
                   "Shader.Find indexes mounted bundle without finding missing shader");

            // Unload(true) BEFORE warmup runs: must purge both pending warmup refs and Shader.Find index.
            assets::unload_asset_bundle(ab, /*unload_all_loaded_objects=*/true);
            expect_eq(render::pending_discovered_shader_count_for_test(), size_t(0),
                      "Unload(true) purges pending discovered shader warmup refs before closing SerializedFile");
            // Calling warmup_scene_shaders() and find_shader() afterwards must not touch freed SerializedFile.
            render::warmup_scene_shaders();
            expect(render::find_shader("BundleTestShader") == nullptr,
                   "Shader.Find after Unload(true) does not dereference freed bundle SerializedFile");
        }
    }

    // --- Regression 2: Pending streamed scenes pinned to originating bundle generation ---
    {
        auto make_scene_bundle = [&](const std::string& bundle_name, const std::string& manifest_cab,
                                     const std::string& scene_path, const std::string& scene_cab,
                                     const std::string& root_name) {
            unity::AssetBundle m;
            m.name = bundle_name;
            m.is_streamed_scene = true;
            m.container.push_back({scene_path, {0, 0, {0, 0}}});
            m.scene_hashes.push_back({scene_path, scene_cab});
            std::vector<uint8_t> sf_m = build_v22_file("6000.0.61f1", true, {t_ab}, {{1, 0, encode_asset_bundle(m)}});
            std::vector<uint8_t> sf_s = build_scene_serialized_file(root_name);
            return build_unityfs_bundle({{manifest_cab, 4, sf_m}, {scene_cab, 4, sf_s}});
        };

        std::vector<uint8_t> b_v1 = make_scene_bundle("pinned_v1", "CAB-pin-m1",
                                                      "Assets/Scenes/PinnedRoom.unity", "CAB-pinned-scene",
                                                      "PinnedV1Root");
        std::vector<uint8_t> b_v2 = make_scene_bundle("pinned_v2", "CAB-pin-m2",
                                                      "Assets/Scenes/PinnedRoom.unity", "CAB-pinned-scene",
                                                      "PinnedV2Root");

        // (a) Single load held at 0.9 -> Unload(false) -> allow activation -> fails cleanly WITHOUT
        //     destroying the currently loaded SurvivorScene!
        const int32_t survivor_h = player::add_empty_scene_for_test("SurvivorScene");
        auto* survivor_go = player::create_game_object("SurvivorGO");
        survivor_go->scene_handle = survivor_h;
        const int32_t survivor_go_id = survivor_go->instance_id;

        AssetBundle* ab1 = assets::load_asset_bundle_from_memory(b_v1.data(), b_v1.size());
        expect(ab1 != nullptr, "PinnedRoom v1 bundle mounts");
        intptr_t op_single = player::queue_load_scene_async("PinnedRoom", -1, /*Single=*/0, false);
        expect(op_single != 0, "Single LoadSceneAsync(PinnedRoom) queued");
        player::async_op_set_allow_activation(op_single, false);
        const int32_t pending_single = player::scene_at(player::scene_count() - 1);

        player::tick_async_scene_ops_for_test("r3_hold_single");
        expect_near(player::async_op_progress(op_single), 0.9, 1e-5, "Single op held at 0.9");

        // Unload originating bundle before activation!
        assets::unload_asset_bundle(ab1, /*unload_all_loaded_objects=*/false);

        g_r3_scene_loaded_events = 0;
        player::set_scene_loaded_observer_for_test(count_r3_scene_loaded);
        player::async_op_set_allow_activation(op_single, true);
        player::tick_async_scene_ops_for_test("r3_activate_unloaded_single");

        expect(player::async_op_is_done(op_single), "stale Single op finishes cleanly on tick");
        expect_eq(g_r3_scene_loaded_events, 0, "stale Single op emits zero sceneLoaded events");
        expect(player::find_scene(pending_single) == nullptr, "stale Single op removes its pending SceneRecord");
        expect(player::scene_is_loaded(survivor_h) && player::active_scene_handle() == survivor_h,
               "failed Single activation preserves currently loaded SurvivorScene untouched");
        expect(find_object(survivor_go_id) == survivor_go && !survivor_go->is_destroyed(),
               "failed Single activation preserves SurvivorGO untouched");
        player::async_op_destroy(op_single);

        // (b) Additive load held at 0.9 -> Unload(false) -> mount replacement bundle with SAME CAB-pinned-scene ->
        //     allow activation -> rejects stale pending load instead of silently loading replacement PinnedV2Root!
        AssetBundle* ab1b = assets::load_asset_bundle_from_memory(b_v1.data(), b_v1.size());
        expect(ab1b != nullptr, "PinnedRoom v1 remounts for replacement-CAB test");
        intptr_t op_add = player::queue_load_scene_async("PinnedRoom", -1, /*Additive=*/1, false);
        expect(op_add != 0, "Additive LoadSceneAsync(PinnedRoom) queued");
        player::async_op_set_allow_activation(op_add, false);
        const int32_t pending_add = player::scene_at(player::scene_count() - 1);
        player::tick_async_scene_ops_for_test("r3_hold_add");
        expect_near(player::async_op_progress(op_add), 0.9, 1e-5, "Additive op held at 0.9");

        assets::unload_asset_bundle(ab1b, /*unload_all_loaded_objects=*/false);
        AssetBundle* ab2 = assets::load_asset_bundle_from_memory(b_v2.data(), b_v2.size());
        expect(ab2 != nullptr, "replacement PinnedRoom v2 mounts at same CAB-pinned-scene");

        g_r3_scene_loaded_events = 0;
        player::async_op_set_allow_activation(op_add, true);
        player::tick_async_scene_ops_for_test("r3_reject_stale_replacement");
        expect(player::async_op_is_done(op_add), "stale Additive op finishes on tick");
        expect_eq(g_r3_scene_loaded_events, 0,
                  "stale Additive op does NOT silently load replacement bundle at same CAB-*");
        expect(player::find_scene(pending_add) == nullptr, "stale Additive pending SceneRecord cleaned up");
        player::async_op_destroy(op_add);

        // Fresh LoadSceneAsync against replacement v2 bundle activates PinnedV2Root cleanly!
        intptr_t op_v2 = player::queue_load_scene_async("PinnedRoom", -1, /*Additive=*/1, false);
        const int32_t v2_handle = player::scene_at(player::scene_count() - 1);
        player::tick_async_scene_ops_for_test("r3_activate_v2");
        expect(player::async_op_is_done(op_v2) && g_r3_scene_loaded_events == 1,
               "fresh LoadSceneAsync against replacement bundle activates cleanly");
        auto v2_roots = player::scene_root_game_objects(v2_handle);
        expect(v2_roots.size() == 1 && v2_roots[0]->name == "PinnedV2Root",
               "fresh LoadSceneAsync loads PinnedV2Root from replacement bundle");

        player::set_scene_loaded_observer_for_test(nullptr);
        player::unload_scene_runtime(v2_handle);
        player::unload_scene_runtime(survivor_h);
        player::async_op_destroy(op_v2);
        assets::unload_asset_bundle(ab2, true);

        // (c) Reentrant sceneUnloaded calling Unload(true) on the incoming streamed-scene AssetBundle
        //     during a Single transition must re-validate inside fill() with zero UAF, zero sceneLoaded,
        //     and clean removal of the pending SceneRecord!
        {
            const int32_t outgoing_h = player::add_empty_scene_for_test("OutgoingScene");
            AssetBundle* ab_reent = assets::load_asset_bundle_from_memory(b_v1.data(), b_v1.size());
            expect(ab_reent != nullptr, "reentrant-unload incoming streamed-scene bundle mounts");
            intptr_t op_reent = player::queue_load_scene_async("PinnedRoom", -1, /*Single=*/0, false);
            expect(op_reent != 0, "Single LoadSceneAsync queued for reentrant sceneUnloaded test");
            const int32_t pending_reent = player::scene_at(player::scene_count() - 1);

            g_r3_scene_loaded_events = 0;
            g_r4_scene_unloaded_fired = 0;
            g_r4_reentrant_unload_bundle = ab_reent;
            player::set_scene_loaded_observer_for_test(count_r3_scene_loaded);
            player::set_scene_unloaded_observer_for_test(r4_reentrant_unload_on_scene_unloaded);

            player::tick_async_scene_ops_for_test("r4_reentrant_unload_during_single");

            player::set_scene_unloaded_observer_for_test(nullptr);
            player::set_scene_loaded_observer_for_test(nullptr);
            g_r4_reentrant_unload_bundle = nullptr;

            expect(g_r4_scene_unloaded_fired == 1, "outgoing sceneUnloaded fired and unloaded incoming bundle");
            expect(!player::scene_is_loaded(outgoing_h), "outgoing scene unloaded");
            expect(player::async_op_is_done(op_reent), "Single op completes cleanly after reentrant bundle Unload(true)");
            expect_eq(g_r3_scene_loaded_events, 0,
                      "reentrant Unload(true) of incoming bundle fails cleanly with zero sceneLoaded");
            expect(player::find_scene(pending_reent) == nullptr,
                   "pending SceneRecord cleaned up after reentrant Unload(true) failure");
            player::async_op_destroy(op_reent);
        }

        // (d) Reentrant Unload(true) triggered INSIDE load_scene_file() between Pass 1 (after
        //     OnAfterDeserialize / ScriptableObject.OnEnable) and Pass 2 (f->objects() + ActiveLoadGuard):
        //     Include an embedded persistent TextAsset in the scene file to also verify Pass 2 does
        //     NOT resurrect retired persistent assets from the closing file, and ScopedFilePin keeps
        //     `f` memory-safe through Pass 2 & ActiveLoadGuard teardown before reclaiming on exit!
        {
            // Build a streamed-scene bundle whose scene file contains BOTH a GameObject+Transform
            // AND an embedded TextAsset (persistent asset referencing CAB-mid-scene).
            TypeTree t_go_local = make_game_object_tree();
            TypeTree t_tr_local = make_transform_tree();
            std::vector<uint8_t> sf_mid_scene = build_v22_file(
                "6000.0.61f1", true, {t_go_local, t_tr_local, t_text},
                {{1000, 0, encode_game_object("MidUnloadRoot", 1001)},
                 {1001, 1, encode_transform(1000)},
                 {1002, 2, encode_text_asset("MidEmbeddedText", "embedded_payload")}});
            unity::AssetBundle mid_meta;
            mid_meta.name = "mid_unload_bundle";
            mid_meta.is_streamed_scene = true;
            mid_meta.container.push_back({"Assets/Scenes/MidUnload.unity", {0, 0, {0, 0}}});
            mid_meta.scene_hashes.push_back({"Assets/Scenes/MidUnload.unity", "CAB-mid-scene"});
            std::vector<uint8_t> sf_mid_manifest =
                build_v22_file("6000.0.61f1", true, {t_ab}, {{1, 0, encode_asset_bundle(mid_meta)}});
            std::vector<uint8_t> b_mid =
                build_unityfs_bundle({{"CAB-mid-m", 4, sf_mid_manifest}, {"CAB-mid-scene", 4, sf_mid_scene}});

            AssetBundle* ab_mid = assets::load_asset_bundle_from_memory(b_mid.data(), b_mid.size());
            expect(ab_mid != nullptr, "mid-load Unload(true) streamed-scene bundle mounts");

            g_r5_mid_unload_bundle = ab_mid;
            g_r5_mid_callback_ran = false;
            g_r5_unmounted_immediately = false;
            g_r5_retired_while_pinned = 0;
            assets::set_scene_load_mid_callback_for_test(r5_unload_bundle_mid_scene_load);

            intptr_t op_mid = player::queue_load_scene_async("MidUnload", -1, /*Additive=*/1, false);
            expect(op_mid != 0, "Additive LoadSceneAsync(MidUnload) queued");
            const int32_t mid_handle = player::scene_at(player::scene_count() - 1);
            player::tick_async_scene_ops_for_test("r5_mid_load_unload_true");

            assets::set_scene_load_mid_callback_for_test(nullptr);
            g_r5_mid_unload_bundle = nullptr;

            expect(g_r5_mid_callback_ran, "mid-load callback fired between Pass 1 and Pass 2");
            expect(g_r5_unmounted_immediately,
                   "Unload(true) during load_scene_file immediately removes CAB-mid-scene from active lookup");
            expect_eq(g_r5_retired_while_pinned, size_t(1),
                      "pinned bundle defers free into retired_bundles_ while load_scene_file holds f");
            expect_eq(assets::db().retired_bundle_count(), size_t(0),
                      "retired_bundle_count drops to 0 immediately when load_scene_file unpins f");
            expect(!assets::db().has_file("CAB-mid-scene"),
                   "CAB-mid-scene remains unmounted after load_scene_file returns");
            expect(player::async_op_is_done(op_mid), "op_mid completes with zero UAF through Pass 2 and ActiveLoadGuard");
            bool embedded_text_survived = false;
            for (Object* o : objects_of_class_raw(ClassID::TextAsset)) {
                if (o && !o->is_destroyed() && o->name == "MidEmbeddedText") embedded_text_survived = true;
            }
            expect(!embedded_text_survived,
                   "embedded TextAsset retired by mid-load Unload(true) is NOT resurrected by Pass 2");

            // Reloading the exact same bundle afterwards works cleanly!
            AssetBundle* ab_mid2 = assets::load_asset_bundle_from_memory(b_mid.data(), b_mid.size());
            expect(ab_mid2 != nullptr, "remounting same bundle after mid-load Unload(true) succeeds");
            assets::unload_asset_bundle(ab_mid2, true);
            player::unload_scene_runtime(mid_handle);
            player::async_op_destroy(op_mid);
        }
    }

    // --- Regression 3: Generation-aware intra-bundle serialized externals across Unload(false) & reload ---
    {
        auto make_two_file_bundle = [&](const std::string& bundle_name, const std::string& cab_a,
                                        const std::string& cab_b, const std::string& dep_text) {
            unity::AssetBundle meta;
            meta.name = bundle_name;
            meta.container.push_back({"Assets/Data/Entry.txt", {0, 1, {0, 701}}});
            std::vector<uint8_t> sf_b = build_v22_file(
                "6000.0.61f1", true, {t_text}, {{702, 0, encode_text_asset("DepText", dep_text)}});
            std::vector<uint8_t> sf_a = build_v22_file(
                "6000.0.61f1", true, {t_text, t_ab},
                {{701, 0, encode_text_asset("Entry", bundle_name)}, {1, 1, encode_asset_bundle(meta)}},
                {"archive:/" + cab_b + "/" + cab_b});
            return build_unityfs_bundle({{cab_a, 4, sf_a}, {cab_b, 4, sf_b}});
        };

        // Test all 3 orders:
        //   0 = eager (resolved before Unload(false))
        //   1 = lazy_before_replace (resolved after Unload(false), before v2 mounts)
        //   2 = lazy_after_replace (resolved ONLY after BOTH Unload(false) AND v2 mounting at same CAB-ext-b!)
        for (int mode = 0; mode < 3; ++mode) {
            const std::string tag = mode == 0 ? "eager" : (mode == 1 ? "lazy_before_replace" : "lazy_after_replace");
            std::vector<uint8_t> b1 = make_two_file_bundle("ext_gen1_" + tag, "CAB-ext-a1", "CAB-ext-b", "GEN_ONE_" + tag);
            std::vector<uint8_t> b2 = make_two_file_bundle("ext_gen2_" + tag, "CAB-ext-a2", "CAB-ext-b", "GEN_TWO_" + tag);

            AssetBundle* ab1 = assets::load_asset_bundle_from_memory(b1.data(), b1.size());
            expect(ab1 != nullptr && ab1->main_file() != nullptr, "2-file bundle v1 mounts (" + tag + ")");
            SerializedFile* cab_a1 = ab1 ? ab1->main_file() : nullptr;
            Object* entry1 = ab1 ? ab1->load_asset("Entry", nullptr) : nullptr;
            expect(entry1 != nullptr, "Entry loaded from CAB-ext-a1 (" + tag + ")");

            SerializedFile* orig_cab_b = nullptr;
            if (mode == 0 && cab_a1) {
                orig_cab_b = assets::db().external(cab_a1, 1);
                expect(orig_cab_b != nullptr, "eager external(cab_a1, 1) resolves before Unload(false)");
            }

            // Unload(false) retires bundle v1 while Entry keeps it alive.
            assets::unload_asset_bundle(ab1, /*unload_all_loaded_objects=*/false);
            expect_eq(assets::db().retired_bundle_count(), size_t(1),
                      ("retired_bundle_count == 1 while Entry survives (" + tag + ")").c_str());

            SerializedFile* ext_after_unload = nullptr;
            if (mode != 2) {
                ext_after_unload = cab_a1 ? assets::db().external(cab_a1, 1) : nullptr;
                expect(ext_after_unload != nullptr && (!orig_cab_b || ext_after_unload == orig_cab_b),
                       "external(cab_a1, 1) resolves to original CAB-ext-b after Unload(false) (" + tag + ")");
                unity::TextAsset dec1;
                expect(ext_after_unload && assets::db().load(assets::db().find(ext_after_unload, 702), dec1) &&
                           dec1.bytes == "GEN_ONE_" + tag,
                       "original CAB-ext-b reads GEN_ONE after Unload(false) (" + tag + ")");
            }

            // Mount replacement bundle v2 at the SAME CAB-ext-b filename!
            AssetBundle* ab2 = assets::load_asset_bundle_from_memory(b2.data(), b2.size());
            expect(ab2 != nullptr && ab2->main_file() != nullptr,
                   "replacement bundle v2 mounts with same CAB-ext-b (" + tag + ")");
            SerializedFile* cab_a2 = ab2 ? ab2->main_file() : nullptr;

            // Open v2's external FIRST in mode == 2 so active files_["cab-ext-b"] is already populated!
            SerializedFile* ext_v2 = cab_a2 ? assets::db().external(cab_a2, 1) : nullptr;
            if (mode == 2) {
                // Before cab_a1's own retired CAB-ext-b is opened, external_if_open(cab_a1, 1) MUST
                // return nullptr (never leak active files_["cab-ext-b"] from bundle v2!).
                expect(cab_a1 && assets::db().external_if_open(cab_a1, 1) == nullptr,
                       "external_if_open(cab_a1, 1) returns nullptr (does not leak v2 CAB-ext-b) before lazy open");
            }
            SerializedFile* ext_v1_still = cab_a1 ? assets::db().external(cab_a1, 1) : nullptr;
            if (mode == 2) {
                expect(cab_a1 && assets::db().external_if_open(cab_a1, 1) == ext_v1_still,
                       "external_if_open(cab_a1, 1) returns retired v1 CAB-ext-b once opened");
            }
            expect(ext_v1_still != nullptr && (!ext_after_unload || ext_v1_still == ext_after_unload) &&
                       ext_v2 != nullptr && ext_v2 != ext_v1_still,
                   "v1 external stays pinned to retired CAB-ext-b while v2 resolves to distinct new CAB-ext-b (" + tag + ")");
            unity::TextAsset dec1_again, dec2;
            expect(ext_v1_still && assets::db().load(assets::db().find(ext_v1_still, 702), dec1_again) &&
                       dec1_again.bytes == "GEN_ONE_" + tag,
                   "v1 external STILL reads GEN_ONE after v2 mounts (" + tag + ")");
            expect(ext_v2 && assets::db().load(assets::db().find(ext_v2, 702), dec2) &&
                       dec2.bytes == "GEN_TWO_" + tag,
                   "v2 external reads GEN_TWO (" + tag + ")");

            // Retiring Entry reclaims retired v1 (including both CAB-ext-a1 and CAB-ext-b) while v2 stays intact!
            if (entry1) player::retire_assets_batch({entry1});
            expect_eq(assets::db().retired_bundle_count(), size_t(0),
                      ("retiring Entry reclaims retired 2-file bundle v1 (" + tag + ")").c_str());
            assets::unload_asset_bundle(ab2, true);
        }
    }
}

void test_icalls_registered() {
    const char* required[] = {
        "UnityEngine.AssetBundle::LoadFromFile_Internal_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.UInt32,System.UInt64)",
        "UnityEngine.AssetBundle::LoadFromFileAsync_Internal_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.UInt32,System.UInt64)",
        "UnityEngine.AssetBundle::LoadFromMemory_Internal(System.Byte[],System.UInt32)",
        "UnityEngine.AssetBundle::LoadFromMemoryAsync_Internal(System.Byte[],System.UInt32)",
        "UnityEngine.AssetBundle::LoadAsset_Internal_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Type)",
        "UnityEngine.AssetBundle::LoadAssetAsync_Internal_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Type)",
        "UnityEngine.AssetBundle::LoadAssetWithSubAssets_Internal_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Type)",
        "UnityEngine.AssetBundle::LoadAssetWithSubAssetsAsync_Internal_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Type)",
        "UnityEngine.AssetBundle::Unload_Injected(System.IntPtr,System.Boolean)",
        "UnityEngine.AssetBundle::UnloadAsync_Injected(System.IntPtr,System.Boolean)",
        "UnityEngine.AssetBundle::GetAllLoadedAssetBundles_Native()",
        "UnityEngine.AssetBundle::GetAllAssetNames_Injected(System.IntPtr)",
        "UnityEngine.AssetBundle::GetAllScenePaths_Injected(System.IntPtr)",
        "UnityEngine.AssetBundleCreateRequest::get_assetBundle_Injected(System.IntPtr)",
        "UnityEngine.AssetBundleRequest::GetResult_Injected(System.IntPtr)",
        "UnityEngine.AssetBundleRequest::get_allAssets_Injected(System.IntPtr)",
        "UnityEngine.Caching::get_ready()",
        "UnityEngine.Caching::set_compressionEnabled(System.Boolean)",
        "UnityEngine.Caching::get_defaultCache_Injected(UnityEngine.Cache&)",
        "UnityEngine.Caching::get_currentCacheForWriting_Injected(UnityEngine.Cache&)",
        "UnityEngine.Caching::set_currentCacheForWriting_Injected(UnityEngine.Cache&)",
        "UnityEngine.Caching::GetCacheByPath_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Cache&)",
        "UnityEngine.Caching::GetCacheByPath_Injected(System.String,UnityEngine.Cache&)",
        "UnityEngine.Caching::GetCacheByPath(System.String)",
        "UnityEngine.Caching::AddCache_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Boolean,UnityEngine.Cache&)",
        "UnityEngine.Caching::AddCache_Injected(System.String,System.Boolean,UnityEngine.Cache&)",
        "UnityEngine.Caching::AddCache(System.String)",
        "UnityEngine.Caching::IsVersionCached_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Hash128&)",
        "UnityEngine.Caching::IsVersionCached_Injected(System.String,UnityEngine.Hash128&)",
        "UnityEngine.Caching::IsVersionCached(System.String,UnityEngine.Hash128)",
        "UnityEngine.Caching::MarkAsUsed_Injected(System.String,UnityEngine.Hash128&)",
        "UnityEngine.Caching::MarkAsUsed(System.String,UnityEngine.Hash128)",
        "UnityEngine.Caching::ClearCachedVersionInternal_Injected(System.String,UnityEngine.Hash128&)",
        "UnityEngine.Caching::ClearCachedVersionInternal(System.String,UnityEngine.Hash128)",
        "UnityEngine.Caching::ClearCachedVersions_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Hash128&,System.Boolean)",
        "UnityEngine.Caching::ClearCachedVersions_Injected(System.String,UnityEngine.Hash128&,System.Boolean)",
        "UnityEngine.Caching::ClearCachedVersions(System.String,UnityEngine.Hash128,System.Boolean)",
        "UnityEngine.Caching::GetCachedVersions(System.String)",
        "UnityEngine.Caching::GetCachedVersions(System.String,System.Collections.Generic.List`1<UnityEngine.Hash128>)",
        "UnityEngine.Cache::Cache_IsValid(System.Int32)",
        "UnityEngine.Cache::Cache_GetPath_Injected(System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&)",
        "UnityEngine.Cache::Cache_GetPath(System.Int32)",
        "UnityEngine.Cache::Cache_SetExpirationDelay(System.Int32,System.Int32)",
        "UnityEngine.Cache::Cache_SetMaximumDiskSpaceAvailable(System.Int32,System.Int64)",
        "UnityEngine.Application::CanStreamedLevelBeLoaded_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
        "UnityEngine.Application::get_backgroundLoadingPriority()",
        "UnityEngine.Application::set_backgroundLoadingPriority(UnityEngine.ThreadPriority)",
        "UnityEngine.Scripting.GarbageCollector::GetMode()",
        "UnityEngine.Scripting.GarbageCollector::SetMode(UnityEngine.Scripting.GarbageCollector/Mode)",
        "UnityEngine.Scripting.GarbageCollector::get_isIncremental()",
        "UnityEngine.Profiling.Profiler::GetMonoHeapSizeLong()",
        "UnityEngine.Profiling.Profiler::GetMonoUsedSizeLong()",
        "UnityEngine.Profiling.Profiler::GetTotalReservedMemoryLong()",
        "UnityEngine.Profiling.Profiler::GetTotalUnusedReservedMemoryLong()",
        "UnityEngine.SceneManagement.SceneUtility::GetScenePathByBuildIndex_Injected(System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&)",
        "UnityEngine.SceneManagement.SceneUtility::GetBuildIndexByScenePath_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
    };
    for (const char* sig : required) {
        expect(icalls::registered_for_test(sig) != nullptr, std::string("icall registered: ") + sig);
    }
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_multi_bundle_cross_externals_and_streams();
    test_stripped_version_0_0_0_fallback();
    {
        TempRuntimeData rt;
        expect(rt.ok, "synthetic global assets::open() succeeds");
        test_assetbundle_lookup_and_streamed_scene();
        if (rt.ok) {
            test_unload_true_false_duplicates_crc_and_retention(rt.root);
            test_streamed_scene_activation_and_reentrant_async_ops();
            test_round2_regressions();
            test_round3_regressions();
        }
    }
    test_icalls_registered();
    return summary("assetbundle");
}
