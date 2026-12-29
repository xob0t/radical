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
#include "assets/assets.h"
#include "lz4.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "serialize/asset_db.h"
#include "serialize/bundle.h"
#include "serialize/classes.h"
#include "serialize/io.h"
#include "serialize/schema.h"
#include "serialize/serialized_file.h"
#include "serialize/typetree.h"
#include "test_assert.h"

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

    // 5. Temp-file LoadFromFile with byte offset > 0.
    namespace stdfs = std::filesystem;
    const stdfs::path tmp_path = stdfs::temp_directory_path() / "radical_assetbundle_offset_test.bundle";
    {
        std::vector<uint8_t> raw_bundle = build_unityfs_bundle({{"CAB-off", 4, sf_assets}});
        std::ofstream out(tmp_path, std::ios::binary);
        const uint8_t pad[32] = {0xAA};
        out.write(reinterpret_cast<const char*>(pad), sizeof(pad));
        out.write(reinterpret_cast<const char*>(raw_bundle.data()), static_cast<std::streamsize>(raw_bundle.size()));
    }
    AssetBundle* off_ab = assets::load_asset_bundle_from_file(tmp_path.string(), 0, 32);
    expect(off_ab != nullptr && off_ab->contains("Assets/UI/Atlas.png"),
           "load_asset_bundle_from_file reads bundle at non-zero offset");
    assets::unload_asset_bundle(off_ab, true);
    std::error_code ec;
    stdfs::remove(tmp_path, ec);

    // Cleanup mounted test bundles.
    assets::unload_asset_bundle(sab, true, &db);
    assets::unload_asset_bundle(ab, true, &db);
    expect(!assets::find_streamed_scene("DeepDock", m), "unloaded streamed-scene bundle no longer resolves");
    player::async_op_destroy(op);
}

void test_icalls_registered() {
    const char* required[] = {
        "UnityEngine.AssetBundle::LoadFromFile_Internal_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.UInt32,System.UInt64)",
        "UnityEngine.AssetBundle::LoadFromFileAsync_Internal_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.UInt32,System.UInt64)",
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
        "UnityEngine.Caching::AddCache_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Boolean,UnityEngine.Cache&)",
        "UnityEngine.Caching::IsVersionCached_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Hash128&)",
        "UnityEngine.Caching::ClearCachedVersions_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Hash128&,System.Boolean)",
        "UnityEngine.Cache::Cache_IsValid(System.Int32)",
        "UnityEngine.Cache::Cache_GetPath_Injected(System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&)",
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

int main() {
    test_multi_bundle_cross_externals_and_streams();
    test_stripped_version_0_0_0_fallback();
    test_assetbundle_lookup_and_streamed_scene();
    test_icalls_registered();
    return summary("assetbundle");
}
