// SerializedFile (format 22), UnityFS LZ4 Bundle (format 7), and TypeTree compiled Program tests:
// - synthetic Unity 6 (format 22) SerializedFile with embedded TypeTrees, unsorted PathIDs, scripts, externals, ref types;
// - compiled TypeTree Program: unknown fixed/variable/nested field skipping with 4-byte alignment, renamed '|' field paths,
//   optional field defaults, scalar conversion, BlobRef file offsets, nested structs, and arrays;
// - synthetic LZ4 UnityFS bundles (inline blocks-info and kBlocksInfoAtEnd + kPaddingAtStart) with multi-block spanning
//   SerializedFile member opened end-to-end through Bundle::open_entry;
// - malformed-length and bounds checks across SerializedFile, Bundle, TypeTree, lz4_decompress, Program, and walk.
#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "lz4.h"
#include "serialize/asset_db.h"
#include "serialize/bundle.h"
#include "serialize/io.h"
#include "serialize/program.h"
#include "serialize/schema.h"
#include "serialize/serialized_file.h"
#include "serialize/typetree.h"
#include "serialize/value.h"
#include "test_assert.h"
#include "test_runner.h"

namespace {

using namespace radical::serialize;
using namespace radical::test;

struct ByteWriter {
    std::vector<uint8_t> buf;
    bool big = false;

    explicit ByteWriter(bool big_endian = false) : big(big_endian) {}

    void u8(uint8_t v) { buf.push_back(v); }
    void i8(int8_t v) { u8(static_cast<uint8_t>(v)); }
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
    void f32(float v) {
        uint32_t bits = 0;
        std::memcpy(&bits, &v, 4);
        u32(bits);
    }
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

// Serializes a finished TypeTree into a format-22 (32-byte node) embedded blob.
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
        w.i32(static_cast<int32_t>(i));  // index
        w.u32(n.meta_flag);
        w.u64(0);  // format >= 19 ref type hash
    }
    w.raw(tree.strings.data(), tree.strings.size());
}

// Helper to build the rich TypeTree used across SerializedFile, Program, and Bundle tests.
TypeTree make_sample_tree(bool include_old_name = false) {
    TypeTree t;
    t.class_id = 1001;
    t.add_node(0, "TestAsset", "Base", -1, 0, 1, 0);
    // Leading unknown fixed fields (coalesced SkipFixed).
    t.add_node(1, "int", "m_UnknownBeforeA", 4, 0, 1, 0);
    t.add_node(1, "float", "m_UnknownBeforeB", 4, 0, 1, 0);
    // Bound string.
    t.add_node(1, "string", "m_Name", -1, 0, 1, 0);
    t.add_node(2, "Array", "Array", -1, kAlignFlag, 1, 0);
    t.add_node(3, "int", "size", 4, 0, 1, 0);
    t.add_node(3, "char", "data", 1, 0, 1, 0);
    // Interleaved unknown variable string + unknown vector<int> + unknown nested struct.
    t.add_node(1, "string", "m_UnknownStr", -1, 0, 1, 0);
    t.add_node(2, "Array", "Array", -1, kAlignFlag, 1, 0);
    t.add_node(3, "int", "size", 4, 0, 1, 0);
    t.add_node(3, "char", "data", 1, 0, 1, 0);
    t.add_node(1, "vector", "m_UnknownInts", -1, 0, 1, 0);
    t.add_node(2, "Array", "Array", -1, 0, 1, 0);
    t.add_node(3, "int", "size", 4, 0, 1, 0);
    t.add_node(3, "int", "data", 4, 0, 1, 0);
    t.add_node(1, "UnknownSub", "m_UnknownSub", -1, 0, 1, 0);
    t.add_node(2, "bool", "flag", 1, kAlignFlag, 1, 0);
    t.add_node(2, "string", "note", -1, 0, 1, 0);
    t.add_node(3, "Array", "Array", -1, kAlignFlag, 1, 0);
    t.add_node(4, "int", "size", 4, 0, 1, 0);
    t.add_node(4, "char", "data", 1, 0, 1, 0);
    // Bound aligned bool + SInt16 (widened to I32).
    t.add_node(1, "bool", "m_Enabled", 1, kAlignFlag, 1, 0);
    t.add_node(1, "SInt16", "m_ShortVal", 2, kAlignFlag, 1, 0);
    // Renamed field (optionally also including old name to test '|' precedence).
    if (include_old_name) {
        t.add_node(1, "int", "m_LegacyValue", 4, 0, 1, 0);
    }
    t.add_node(1, "int", "m_RenamedValue", 4, 0, 1, 0);
    // Nested struct.
    t.add_node(1, "Vec2", "m_Pos", 8, 0, 1, 0);
    t.add_node(2, "float", "x", 4, 0, 1, 0);
    t.add_node(2, "float", "y", 4, 0, 1, 0);
    // Array of structs with an internal unknown field to skip per element.
    t.add_node(1, "vector", "m_Items", -1, 0, 1, 0);
    t.add_node(2, "Array", "Array", -1, 0, 1, 0);
    t.add_node(3, "int", "size", 4, 0, 1, 0);
    t.add_node(3, "Item", "data", -1, 0, 1, 0);
    t.add_node(4, "int", "id", 4, 0, 1, 0);
    t.add_node(4, "float", "ignored", 4, 0, 1, 0);
    t.add_node(4, "string", "label", -1, 0, 1, 0);
    t.add_node(5, "Array", "Array", -1, kAlignFlag, 1, 0);
    t.add_node(6, "int", "size", 4, 0, 1, 0);
    t.add_node(6, "char", "data", 1, 0, 1, 0);
    // TypelessData blob (aligned after).
    t.add_node(1, "TypelessData", "m_RawBlob", -1, kAlignFlag, 1, 0);
    // Trailing bound int after blob to prove alignment held.
    t.add_node(1, "int", "m_Tail", 4, 0, 1, 0);
    expect(t.finish(), "make_sample_tree finish()", false);
    return t;
}

std::vector<uint8_t> encode_sample_object(const std::string& name, bool enabled, int16_t short_val,
                                          int32_t renamed_val, float px, float py,
                                          const std::vector<std::pair<int32_t, std::string>>& items,
                                          const std::vector<uint8_t>& blob, int32_t tail,
                                          bool include_old_name = false, int32_t old_val = 0) {
    ByteWriter w(false);
    w.i32(0x11223344);                 // m_UnknownBeforeA
    w.f32(3.5f);                       // m_UnknownBeforeB
    w.aligned_string(name);            // m_Name
    w.aligned_string("skip-me-text");  // m_UnknownStr
    w.i32(3);                          // m_UnknownInts.size
    w.i32(10);
    w.i32(20);
    w.i32(30);
    w.boolean(true);                   // m_UnknownSub.flag (aligned)
    w.align(4);
    w.aligned_string("nested-skip");   // m_UnknownSub.note
    w.boolean(enabled);                // m_Enabled (aligned)
    w.align(4);
    w.i16(short_val);                  // m_ShortVal (aligned)
    w.align(4);
    if (include_old_name) w.i32(old_val);
    w.i32(renamed_val);                // m_RenamedValue
    w.f32(px);                         // m_Pos.x
    w.f32(py);                         // m_Pos.y
    w.i32(static_cast<int32_t>(items.size()));
    for (const auto& it : items) {
        w.i32(it.first);               // id
        w.f32(-9.25f);                 // ignored
        w.aligned_string(it.second);   // label
    }
    w.i32(static_cast<int32_t>(blob.size()));
    w.raw(blob.data(), blob.size());
    w.align(4);
    w.i32(tail);                       // m_Tail
    return w.buf;
}

TypeTree make_monobehaviour_tree() {
    TypeTree t;
    t.class_id = 114;
    t.add_node(0, "MonoBehaviour", "Base", -1, 0, 1, 0);
    t.add_node(1, "int", "m_Enabled", 4, 0, 1, 0);
    expect(t.finish(), "make_monobehaviour_tree finish()", false);
    return t;
}

struct SyntheticObj {
    int64_t path_id;
    int32_t type_index;
    std::vector<uint8_t> payload;
};

// Builds a complete, valid Unity 6 format-22 SerializedFile.
std::vector<uint8_t> build_v22_serialized_file(const TypeTree& t0, const TypeTree& t1,
                                               const std::vector<SyntheticObj>& objs) {
    // 1. Metadata (little-endian), laid out starting at absolute offset 48 (after 48-byte BE header).
    ByteWriter meta(false);
    // Reserve 48 bytes at the front so align(4) calls match absolute file offsets (same as SerializedFile::parse).
    meta.buf.resize(48, 0);
    meta.cstr("6000.0.60f1");  // unity_version
    meta.i32(19);              // platform (StandaloneWindows64)
    meta.boolean(true);        // enable_type_tree

    // Types table (2 types).
    meta.i32(2);
    // Type 0: class 1001.
    meta.i32(t0.class_id);
    meta.boolean(false);  // stripped
    meta.i16(-1);         // script_type_index
    meta.raw(t0.layout_hash(), 16);
    write_typetree_blob_v22(meta, t0);
    meta.i32(0);          // dependencies count (format >= 21)

    // Type 1: MonoBehaviour (class 114, has script_id + old_type_hash).
    meta.i32(114);
    meta.boolean(false);
    meta.i16(0);  // script_type_index = 0
    uint8_t script_id[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    meta.raw(script_id, 16);
    meta.raw(t1.layout_hash(), 16);
    write_typetree_blob_v22(meta, t1);
    meta.i32(0);  // dependencies count

    // Object table (compute relative offsets inside data section).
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

    // Scripts table (1 script).
    meta.i32(1);
    meta.i32(1);      // file_index = 1 (first external)
    meta.align(4);
    meta.i64(7777);   // script path_id

    // Externals table (1 external).
    meta.i32(1);
    meta.cstr("");    // temp_empty
    uint8_t ext_guid[16] = {0xAA};
    meta.raw(ext_guid, 16);
    meta.i32(0);
    meta.cstr("library/unity default resources");

    // Ref types table (0 entries, format >= 20).
    meta.i32(0);

    // User information.
    meta.cstr("synthetic-v22");

    const uint32_t metadata_size = static_cast<uint32_t>(meta.buf.size() - 48);
    // Align data_offset to 16 bytes after metadata.
    meta.align(16);
    const uint64_t data_offset = meta.buf.size();

    // Append object payloads.
    for (size_t i = 0; i < objs.size(); ++i) {
        const size_t target = static_cast<size_t>(data_offset + rel_offsets[i]);
        if (meta.buf.size() < target) meta.buf.resize(target, 0);
        meta.raw(objs[i].payload.data(), objs[i].payload.size());
    }
    const uint64_t total_size = meta.buf.size();

    // Write 48-byte big-endian format-22 header into bytes [0..48).
    ByteWriter hdr(true);
    hdr.u32(0);              // legacy metadata_size (0 for format 22)
    hdr.u32(0);              // legacy file_size (0 for format 22)
    hdr.u32(22);             // format 22
    hdr.u32(0);              // legacy data_offset (0 for format 22)
    hdr.u8(0);               // big_endian = false
    hdr.u8(0); hdr.u8(0); hdr.u8(0);
    hdr.u32(metadata_size);  // format 22 metadata_size
    hdr.u64(total_size);     // format 22 file_size
    hdr.u64(data_offset);    // format 22 data_offset
    hdr.u64(0);              // reserved
    std::memcpy(meta.buf.data(), hdr.buf.data(), 48);
    return meta.buf;
}

std::vector<uint8_t> lz4_compress_block(const uint8_t* src, size_t len) {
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

// Builds a format-7 UnityFS bundle with LZ4-compressed blocks and blocks-info.
std::vector<uint8_t> build_unityfs_lz4_bundle(const std::vector<BundleMemberSpec>& members, size_t block_size,
                                              bool info_at_end, bool pad_data_start) {
    // Concatenate member stream.
    std::vector<uint8_t> stream;
    std::vector<uint64_t> member_offsets;
    for (const auto& m : members) {
        member_offsets.push_back(stream.size());
        stream.insert(stream.end(), m.data.begin(), m.data.end());
    }

    // Slice stream into LZ4-compressed blocks.
    struct CompressedBlock {
        uint32_t uncomp;
        std::vector<uint8_t> comp;
    };
    std::vector<CompressedBlock> blocks;
    for (size_t off = 0; off < stream.size(); off += block_size) {
        size_t chunk = std::min(block_size, stream.size() - off);
        blocks.push_back({static_cast<uint32_t>(chunk), lz4_compress_block(stream.data() + off, chunk)});
    }

    // Encode uncompressed blocks-info (big-endian).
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
        info.u64(member_offsets[i]);
        info.u64(members[i].data.size());
        info.u32(members[i].flags);
        info.cstr(members[i].path);
    }
    std::vector<uint8_t> packed_info = lz4_compress_block(info.buf.data(), info.buf.size());

    uint32_t flags = 2u | 0x40u;  // LZ4 blocks info + combined
    if (info_at_end) flags |= 0x80u;
    if (pad_data_start) flags |= 0x200u;

    // Build header with placeholder total size, then patch total size once assembled.
    ByteWriter out(true);
    out.cstr("UnityFS");
    out.u32(7);           // format 7 (aligns to 16 before blocks info)
    out.cstr("5.x.x");    // engine version
    out.cstr("6000.0.60f1");
    const size_t total_size_pos = out.buf.size();
    out.u64(0);           // placeholder bundle size
    out.u32(static_cast<uint32_t>(packed_info.size()));
    out.u32(static_cast<uint32_t>(info.buf.size()));
    out.u32(flags);
    out.align(16);        // format 7 alignment

    if (!info_at_end) {
        out.raw(packed_info.data(), packed_info.size());
        if (pad_data_start) out.align(16);
        for (const auto& b : blocks) out.raw(b.comp.data(), b.comp.size());
    } else {
        if (pad_data_start) out.align(16);
        for (const auto& b : blocks) out.raw(b.comp.data(), b.comp.size());
        out.raw(packed_info.data(), packed_info.size());
    }

    // Patch big-endian uint64 total size.
    uint64_t total = out.buf.size();
    for (int i = 0; i < 8; ++i) out.buf[total_size_pos + i] = static_cast<uint8_t>(total >> (56 - i * 8));
    return out.buf;
}

// Target C++ structs for Program::compile tests.
struct DecodedVec2 {
    float x = 0.0f;
    float y = 0.0f;
};
struct DecodedItem {
    int32_t id = 0;
    std::string label;
};
struct DecodedAsset {
    std::string name;
    bool enabled = false;
    int32_t short_as_i32 = 0;
    int32_t migrated = -1;
    int32_t optional_missing = 4242;
    DecodedVec2 pos;
    std::vector<DecodedItem> items;
    BlobRef raw_blob;
    int32_t tail = 0;
};

const Field kVec2Fields[] = {
    RADICAL_SER_FIELD(DecodedVec2, "x", F32, x),
    RADICAL_SER_FIELD(DecodedVec2, "y", F32, y),
};
const FieldTable kVec2Table = {"DecodedVec2", kVec2Fields, 2};

const Field kItemFields[] = {
    RADICAL_SER_FIELD(DecodedItem, "id", I32, id),
    RADICAL_SER_FIELD(DecodedItem, "label", String, label),
};
const FieldTable kItemTable = {"DecodedItem", kItemFields, 2};
const ArrayOps kItemArrayOps = {&kItemTable, vec_resize<std::vector<DecodedItem>>, vec_at<std::vector<DecodedItem>>};

const Field kAssetFields[] = {
    RADICAL_SER_FIELD(DecodedAsset, "m_Name", String, name),
    RADICAL_SER_FIELD(DecodedAsset, "m_Enabled", Bool, enabled),
    RADICAL_SER_FIELD(DecodedAsset, "m_ShortVal", I32, short_as_i32),
    RADICAL_SER_FIELD(DecodedAsset, "m_LegacyValue|m_RenamedValue", I32, migrated),
    RADICAL_SER_FIELD_OPT(DecodedAsset, "m_OnlyInFutureUnity", I32, optional_missing),
    RADICAL_SER_STRUCT(DecodedAsset, "m_Pos", pos, &kVec2Table),
    RADICAL_SER_ARRAY(DecodedAsset, "m_Items", items, &kItemArrayOps),
    RADICAL_SER_FIELD(DecodedAsset, "m_RawBlob", BlobRef, raw_blob),
    RADICAL_SER_FIELD(DecodedAsset, "m_Tail", I32, tail),
};
const FieldTable kAssetTable = {"DecodedAsset", kAssetFields, 9};

void verify_decoded_asset(const DecodedAsset& a, uint64_t obj_file_offset, const std::vector<uint8_t>& obj_bytes,
                          const std::vector<uint8_t>& expected_blob, int32_t expected_migrated, const char* tag) {
    expect_eq(a.name, std::string("HeroSprite"), tag);
    expect(a.enabled, std::string(tag) + ": enabled");
    expect_eq(a.short_as_i32, -1234, tag);
    expect_eq(a.migrated, expected_migrated, tag);
    expect_eq(a.optional_missing, 4242, tag);
    expect_near(a.pos.x, 12.5, 1e-6, tag);
    expect_near(a.pos.y, -7.25, 1e-6, tag);
    expect_eq(a.items.size(), size_t(2), tag);
    if (a.items.size() == 2) {
        expect_eq(a.items[0].id, 7, tag);
        expect_eq(a.items[0].label, std::string("alpha"), tag);
        expect_eq(a.items[1].id, 99, tag);
        expect_eq(a.items[1].label, std::string("beta-item"), tag);
    }
    expect_eq(a.raw_blob.size, static_cast<uint32_t>(expected_blob.size()), tag);
    expect(a.raw_blob.file_offset >= obj_file_offset &&
               a.raw_blob.file_offset - obj_file_offset + a.raw_blob.size <= obj_bytes.size(),
           std::string(tag) + ": BlobRef within object bounds");
    if (a.raw_blob.file_offset >= obj_file_offset &&
        a.raw_blob.file_offset - obj_file_offset + a.raw_blob.size <= obj_bytes.size()) {
        size_t rel = static_cast<size_t>(a.raw_blob.file_offset - obj_file_offset);
        expect(std::memcmp(obj_bytes.data() + rel, expected_blob.data(), expected_blob.size()) == 0,
               std::string(tag) + ": BlobRef points to exact payload bytes");
    }
    expect_eq(a.tail, 0x0055AA33, tag);
}

void test_v22_serialized_file_and_program() {
    TypeTree t0 = make_sample_tree(false);
    TypeTree t1 = make_monobehaviour_tree();
    const std::vector<uint8_t> blob = {0xDE, 0xAD, 0xBE, 0xEF, 0x42};
    std::vector<uint8_t> p_main = encode_sample_object(
        "HeroSprite", true, -1234, 888, 12.5f, -7.25f, {{7, "alpha"}, {99, "beta-item"}}, blob, 0x0055AA33);
    std::vector<uint8_t> p_second = encode_sample_object("Second", false, 5, 111, 1.0f, 2.0f, {}, {1, 2}, 77);
    ByteWriter mb(false);
    mb.i32(1);

    // Intentionally store path_ids out of order (200, 50, 100) to exercise SerializedFile::find() unsorted lookup.
    std::vector<SyntheticObj> objs = {
        {200, 0, p_second},
        {50, 1, mb.buf},
        {100, 0, p_main},
    };
    std::vector<uint8_t> raw = build_v22_serialized_file(t0, t1, objs);

    MemoryFile probe(raw);
    expect(SerializedFile::looks_serialized(probe), "v22 file passes looks_serialized");

    std::string err;
    auto sf = SerializedFile::open(std::make_unique<MemoryFile>(raw), "synthetic.assets", nullptr, &err);
    expect(sf != nullptr, "v22 SerializedFile::open succeeds (" + err + ")");
    if (!sf) return;

    expect_eq(sf->format(), 22u, "v22 format");
    expect(!sf->big_endian(), "v22 little-endian metadata");
    expect_eq(sf->unity_version(), std::string("6000.0.60f1"), "v22 unity_version");
    expect_eq(sf->target_platform(), 19, "v22 target_platform");
    expect(sf->has_type_trees(), "v22 has_type_trees");
    expect_eq(sf->types().size(), size_t(2), "v22 type count");
    expect_eq(sf->objects().size(), size_t(3), "v22 object count");
    expect_eq(sf->scripts().size(), size_t(1), "v22 scripts count");
    expect_eq(sf->scripts()[0].file_index, 1, "v22 script file_index");
    expect_eq(sf->scripts()[0].path_id, int64_t(7777), "v22 script path_id");
    expect_eq(sf->externals().size(), size_t(1), "v22 externals count");
    expect_eq(sf->externals()[0].path, std::string("library/unity default resources"), "v22 external path");
    expect_eq(sf->user_information(), std::string("synthetic-v22"), "v22 user_information");
    expect(sf->types()[1].has_script_id && sf->types()[1].script_id[0] == 1 && sf->types()[1].script_id[15] == 16,
           "v22 MonoBehaviour script_id preserved");

    // Unsorted find().
    const ObjectInfo* o50 = sf->find(50);
    const ObjectInfo* o100 = sf->find(100);
    const ObjectInfo* o200 = sf->find(200);
    expect(o50 && o100 && o200 && sf->find(999) == nullptr, "unsorted path_id lookup finds all 3 and misses 999");
    if (!o100 || !o50) return;

    expect_eq(sf->object_class_id(*o50), 114, "o50 class_id");
    expect_eq(sf->object_script_type_index(*o50), int16_t(0), "o50 script_type_index");
    expect_eq(sf->object_class_id(*o100), 1001, "o100 class_id");

    // Embedded layout & MD4 hash match.
    const TypeLayout& lay = sf->layout(*o100);
    expect(lay.source == TypeLayout::Source::Embedded && lay.tree != nullptr, "o100 uses embedded TypeTree");
    if (!lay.tree) return;
    expect(std::memcmp(lay.tree->layout_hash(), t0.layout_hash(), 16) == 0, "parsed TypeTree MD4 matches source");

    // Read raw object and walk dynamically.
    std::vector<uint8_t> bytes;
    expect(sf->read_object(*o100, bytes) && bytes == p_main, "read_object matches exact payload");
    ByteReader wr(bytes.data(), bytes.size(), false);
    Value root;
    WalkResult res = walk(*lay.tree, wr, root);
    expect(res.ok && res.consumed == bytes.size(), "walk() consumes full v22 object (" + res.error + ")");
    if (res.ok) {
        const Value* vn = root.field(*lay.tree, "m_Name");
        const Value* vt = root.field(*lay.tree, "m_Tail");
        expect(vn && vn->kind == Value::Kind::String && vn->s == "HeroSprite", "walk() reads m_Name");
        expect(vt && vt->kind == Value::Kind::Int && vt->i == 0x0055AA33, "walk() reads m_Tail");
    }

    // Compiled Program: unknown field skipping, renamed '|' path fallback, optional default, BlobRef, arrays.
    auto prog = Program::compile(*lay.tree, kAssetTable, "TestAsset");
    expect(prog != nullptr && prog->op_count() > 0, "Program::compile succeeds");
    DecodedAsset decoded;
    ByteReader pr(bytes.data(), bytes.size(), false);
    expect(prog->run(pr, &decoded, sf->object_offset(*o100)) && pr.remaining() == 0,
           "Program::run consumes entire object cleanly");
    verify_decoded_asset(decoded, sf->object_offset(*o100), bytes, blob, 888, "v22 Program");

    // Renamed '|' precedence: when m_LegacyValue IS present, first alternative wins over m_RenamedValue.
    TypeTree t_both = make_sample_tree(true);
    std::vector<uint8_t> p_both = encode_sample_object(
        "HeroSprite", true, -1234, 888, 12.5f, -7.25f, {{7, "alpha"}, {99, "beta-item"}}, blob, 0x0055AA33, true, 555);
    auto prog_both = Program::compile(t_both, kAssetTable, "TestAssetBoth");
    DecodedAsset decoded_both;
    ByteReader br(p_both.data(), p_both.size(), false);
    expect(prog_both->run(br, &decoded_both, 4096) && br.remaining() == 0, "Program::run with both legacy & renamed");
    verify_decoded_asset(decoded_both, 4096, p_both, blob, 555, "v22 Program '|' precedence");
}

void test_lz4_unityfs_bundle() {
    // Build a v22 SerializedFile large enough (> 600 bytes) to span multiple 256-byte LZ4 bundle blocks.
    TypeTree t0 = make_sample_tree(false);
    TypeTree t1 = make_monobehaviour_tree();
    std::vector<uint8_t> blob = {10, 20, 30, 40, 50, 60, 70};
    std::vector<uint8_t> p_main = encode_sample_object(
        "HeroSprite", true, -1234, 888, 12.5f, -7.25f, {{7, "alpha"}, {99, "beta-item"}}, blob, 0x0055AA33);
    ByteWriter mb(false);
    mb.i32(1);
    std::vector<uint8_t> sf_bytes = build_v22_serialized_file(t0, t1, {{100, 0, p_main}, {50, 1, mb.buf}});
    expect(sf_bytes.size() > 512, "synthetic v22 file spans multiple 256-byte blocks");

    std::vector<uint8_t> raw_res(300);
    for (size_t i = 0; i < raw_res.size(); ++i) raw_res[i] = static_cast<uint8_t>((i * 37) & 0xFF);

    std::vector<BundleMemberSpec> members = {
        {"CAB-test/level0", 4, sf_bytes},
        {"CAB-test/level0.resS", 0, raw_res},
    };

    for (bool at_end : {false, true}) {
        const std::string mode = at_end ? "info-at-end+pad" : "inline-info";
        std::vector<uint8_t> bdata = build_unityfs_lz4_bundle(members, 256, at_end, at_end);
        auto mem = std::make_shared<MemoryFile>(bdata);
        expect(Bundle::is_bundle(*mem), "Bundle::is_bundle (" + mode + ")");

        std::string err;
        auto bundle = Bundle::open(mem, &err);
        expect(bundle != nullptr, "Bundle::open succeeds (" + mode + "): " + err);
        if (!bundle) continue;

        expect_eq(bundle->format(), 7u, "bundle format 7");
        expect_eq(bundle->engine_version(), std::string("5.x.x"), "bundle engine_version");
        expect_eq(bundle->revision(), std::string("6000.0.60f1"), "bundle revision");
        expect(bundle->blocks().size() >= 3, "bundle split into >= 3 LZ4 blocks (" + mode + ")");
        expect_eq(bundle->entries().size(), size_t(2), "bundle entry count");

        // Open the SerializedFile directly from the bundle entry (streaming across LZ4 block boundaries).
        auto entry0 = bundle->open_entry(bundle->entries()[0]);
        auto sf = SerializedFile::open(std::move(entry0), bundle->entries()[0].path, nullptr, &err);
        expect(sf != nullptr, "SerializedFile::open from LZ4 bundle entry (" + mode + "): " + err);
        if (sf) {
            const ObjectInfo* o100 = sf->find(100);
            expect(o100 != nullptr, "found object 100 inside bundled v22 file");
            if (o100) {
                std::vector<uint8_t> obj_bytes;
                expect(sf->read_object(*o100, obj_bytes) && obj_bytes == p_main,
                       "bundled read_object matches exact payload across blocks");
                const TypeLayout& lay = sf->layout(*o100);
                auto prog = Program::compile(*lay.tree, kAssetTable, nullptr);
                DecodedAsset decoded;
                ByteReader pr(obj_bytes.data(), obj_bytes.size(), false);
                expect(prog && prog->run(pr, &decoded, sf->object_offset(*o100)),
                       "bundled Program::run succeeds (" + mode + ")");
                verify_decoded_asset(decoded, sf->object_offset(*o100), obj_bytes, blob, 888, mode.c_str());
            }
        }

        // Open second raw entry and check exact bytes + out-of-range read rejection.
        auto entry1 = bundle->open_entry(bundle->entries()[1]);
        std::vector<uint8_t> got(raw_res.size());
        expect(entry1->size() == raw_res.size() && entry1->read(0, got.data(), got.size()) && got == raw_res,
               "second bundle entry reads exact bytes (" + mode + ")");
        uint8_t extra = 0;
        expect(!entry1->read(raw_res.size(), &extra, 1), "entry read past EOF returns false");
        expect(!entry1->read(raw_res.size() - 2, &extra, 4), "entry straddling EOF returns false");
    }

    // Direct lz4_decompress: valid overlapping RLE match + malformed inputs.
    {
        // Token 0x10: 1 literal ('A'), offset=1, match=4 -> "AAAAA" (5 bytes).
        const uint8_t rle[] = {0x10, 'A', 0x01, 0x00};
        uint8_t dst[16] = {};
        expect_eq(lz4_decompress(rle, sizeof(rle), dst, 5), 5L, "lz4_decompress overlapping RLE match");
        expect(std::memcmp(dst, "AAAAA", 5) == 0, "lz4_decompress RLE output matches");

        // Zero match offset -> -1.
        const uint8_t bad_off0[] = {0x10, 'A', 0x00, 0x00};
        expect_eq(lz4_decompress(bad_off0, sizeof(bad_off0), dst, sizeof(dst)), -1L, "lz4_decompress rejects off==0");

        // Offset > op -> -1.
        const uint8_t bad_off_hi[] = {0x10, 'A', 0x05, 0x00};
        expect_eq(lz4_decompress(bad_off_hi, sizeof(bad_off_hi), dst, sizeof(dst)), -1L, "lz4_decompress rejects off>op");

        // Match overflows dst_len -> -1.
        expect_eq(lz4_decompress(rle, sizeof(rle), dst, 4), -1L, "lz4_decompress rejects dst overflow");

        // Truncated literal length extension (token 0xF0, no continuation byte) -> -1.
        const uint8_t trunc_lit[] = {0xF0};
        expect_eq(lz4_decompress(trunc_lit, sizeof(trunc_lit), dst, sizeof(dst)), -1L,
                  "lz4_decompress rejects truncated literal length");
        expect_eq(lz4_decompress_partial(trunc_lit, sizeof(trunc_lit), dst, 4), -1L,
                  "lz4_decompress_partial rejects truncated literal length extension");

        // Truncated literal run before target_len (declares 8 literals, only 3 bytes present, target_len=5) -> -1.
        const uint8_t trunc_lit_run[] = {0x80, 'A', 'B', 'C'};
        expect_eq(lz4_decompress_partial(trunc_lit_run, sizeof(trunc_lit_run), dst, 5), -1L,
                  "lz4_decompress_partial rejects literal run truncated before target_len");
        // Documented prefix-stop contract: when target_len=3 is satisfied before the unconsumed tail of
        // the literal run, LZ4_decompress_safe_partial returns 3 valid prefix bytes without reading past src_len.
        std::memset(dst, 0xCC, sizeof(dst));
        expect_eq(lz4_decompress_partial(trunc_lit_run, sizeof(trunc_lit_run), dst, 3), 3L,
                  "lz4_decompress_partial stops cleanly once target_len prefix bytes are written");
        expect(std::memcmp(dst, "ABC", 3) == 0 && dst[3] == 0xCC,
               "lz4_decompress_partial prefix-stop preserves exact bytes and bounds");

        // Extended literal run truncated beyond requested prefix (declares 15+0 literals, 3 bytes present):
        // liblz4 rejects the short stream on read_variable_length and falls back to lz4_decompress_partial_fallback,
        // which must still return "ABC" for target_len=3 and -1 for target_len=5.
        const uint8_t trunc_ext_lit[] = {0xF0, 0x00, 'A', 'B', 'C'};
        std::memset(dst, 0xCC, sizeof(dst));
        expect_eq(lz4_decompress_partial(trunc_ext_lit, sizeof(trunc_ext_lit), dst, 3), 3L,
                  "lz4_decompress_partial fallback returns prefix from truncated extended literal run");
        expect(std::memcmp(dst, "ABC", 3) == 0 && dst[3] == 0xCC,
               "lz4_decompress_partial extended literal prefix preserves exact bytes and bounds");
        expect_eq(lz4_decompress_partial(trunc_ext_lit, sizeof(trunc_ext_lit), dst, 5), -1L,
                  "lz4_decompress_partial rejects extended literal run truncated before target_len");

        // Zero match offset followed by sufficient trailing literals (10 41 00 00 80 + 8 literals):
        // liblz4's fast path would accept offset == 0 unless rejected explicitly; both full and partial
        // decodes past the initial literal must return -1.
        const uint8_t zero_off_trail[] = {0x10, 'A', 0x00, 0x00, 0x80, '1', '2', '3', '4', '5', '6', '7', '8'};
        expect_eq(lz4_decompress(zero_off_trail, sizeof(zero_off_trail), dst, sizeof(dst)), -1L,
                  "lz4_decompress rejects zero match offset even with trailing literals");
        expect_eq(lz4_decompress_partial(zero_off_trail, sizeof(zero_off_trail), dst, 5), -1L,
                  "lz4_decompress_partial rejects zero match offset past initial literal (target=5)");
        expect_eq(lz4_decompress_partial(zero_off_trail, sizeof(zero_off_trail), dst, 13), -1L,
                  "lz4_decompress_partial rejects zero match offset with trailing literals (target=13)");
        std::memset(dst, 0xCC, sizeof(dst));
        expect_eq(lz4_decompress_partial(zero_off_trail, sizeof(zero_off_trail), dst, 1), 1L,
                  "lz4_decompress_partial stops at target=1 before reaching trailing zero-offset match");
        expect(dst[0] == 'A' && dst[1] == 0xCC,
               "lz4_decompress_partial target=1 writes exact literal byte");

        // Truncated match offset before target_len (2 literals + 1 offset byte, target_len=4) -> -1.
        const uint8_t trunc_off[] = {0x20, 'A', 'B', 0x01};
        expect_eq(lz4_decompress_partial(trunc_off, sizeof(trunc_off), dst, 4), -1L,
                  "lz4_decompress_partial rejects truncated match offset before target_len");

        // Overlapping memcpy match paths: off == 1, 2, 3, off == match, off > match (both full and partial).
        // 1) off=2, match=9 ("AB" -> "ABABABABABA", 11 bytes)
        const uint8_t rle2[] = {0x25, 'A', 'B', 0x02, 0x00};
        uint8_t out2[16] = {};
        expect_eq(lz4_decompress(rle2, sizeof(rle2), out2, 11), 11L, "lz4_decompress off=2 overlap");
        expect(std::memcmp(out2, "ABABABABABA", 11) == 0, "lz4_decompress off=2 output matches");
        expect_eq(lz4_decompress_partial(rle2, sizeof(rle2), out2, 7), 7L, "lz4_decompress_partial off=2 stops at 7");
        expect(std::memcmp(out2, "ABABABA", 7) == 0, "lz4_decompress_partial off=2 prefix matches");

        // 2) off=3, match=10 ("XYZ" -> "XYZXYZXYZXYZX", 13 bytes)
        const uint8_t rle3[] = {0x36, 'X', 'Y', 'Z', 0x03, 0x00};
        uint8_t out3[16] = {};
        expect_eq(lz4_decompress(rle3, sizeof(rle3), out3, 13), 13L, "lz4_decompress off=3 overlap");
        expect(std::memcmp(out3, "XYZXYZXYZXYZX", 13) == 0, "lz4_decompress off=3 output matches");
        expect_eq(lz4_decompress_partial(rle3, sizeof(rle3), out3, 8), 8L, "lz4_decompress_partial off=3 stops at 8");
        expect(std::memcmp(out3, "XYZXYZXY", 8) == 0, "lz4_decompress_partial off=3 prefix matches");

        // 3) off == match (4) and off > match (6 > 4): "ABCDEF" + match(off=4,len=4:"CDEF") + match(off=6,len=4:"EFCD")
        const uint8_t non_overlap[] = {0x60, 'A', 'B', 'C', 'D', 'E', 'F', 0x04, 0x00, 0x00, 0x06, 0x00};
        uint8_t out4[16] = {};
        expect_eq(lz4_decompress(non_overlap, sizeof(non_overlap), out4, 14), 14L,
                  "lz4_decompress off==match and off>match");
        expect(std::memcmp(out4, "ABCDEFCDEFEFCD", 14) == 0, "lz4_decompress off>=match output matches");
        expect_eq(lz4_decompress_partial(non_overlap, sizeof(non_overlap), out4, 11), 11L,
                  "lz4_decompress_partial off>=match stops at 11");
        expect(std::memcmp(out4, "ABCDEFCDEFE", 11) == 0, "lz4_decompress_partial off>=match prefix matches");
    }
}

void test_bundle_cache_boost_oom_and_asset_db_mount() {
    namespace fs = std::filesystem;
    // Build a multi-block UnityFS bundle with 6 blocks of 256 bytes each and duplicate basenames.
    std::vector<uint8_t> member_a(600), member_b(600), member_dup(336);
    for (size_t i = 0; i < member_a.size(); ++i) member_a[i] = static_cast<uint8_t>((i * 13 + 7) & 0xFF);
    for (size_t i = 0; i < member_b.size(); ++i) member_b[i] = static_cast<uint8_t>((i * 29 + 3) & 0xFF);
    for (size_t i = 0; i < member_dup.size(); ++i) member_dup[i] = static_cast<uint8_t>((i * 53 + 11) & 0xFF);

    const std::vector<BundleMemberSpec> members = {
        {"CAB-aaa/sub/data.bin", 0, member_a},
        {"CAB-bbb/other/data.bin", 0, member_dup},
        {"CAB-aaa/stream.resS", 0, member_b},
    };
    const std::vector<uint8_t> bbytes = build_unityfs_lz4_bundle(members, 256, true, true);

    std::string err;
    expect(Bundle::open(nullptr, &err) == nullptr, "Bundle::open rejects null file");

    auto bundle = Bundle::open(std::make_shared<MemoryFile>(bbytes), &err);
    expect(bundle != nullptr, "Bundle::open succeeds for cache/boost/OOM tests");
    if (!bundle) return;

    // 1. find_entry() path normalization, exact precedence over duplicate basenames, and basename fallback.
    {
        const Bundle::Entry* e_exact1 = bundle->find_entry("\\CAB-AAA\\SUB\\DATA.BIN");
        const Bundle::Entry* e_exact2 = bundle->find_entry("/cab-bbb/OTHER/data.bin");
        const Bundle::Entry* e_base = bundle->find_entry("stream.ress");
        const Bundle::Entry* e_miss = bundle->find_entry("does_not_exist.bin");
        expect(e_exact1 && e_exact1->size == member_a.size(), "find_entry normalizes leading slashes, backslashes, and case");
        expect(e_exact2 && e_exact2->size == member_dup.size(), "find_entry exact path beats duplicate basename");
        expect(e_base && e_base->size == member_b.size(), "find_entry falls back to basename");
        expect(e_miss == nullptr, "find_entry returns null for missing entry");
    }

    // 2. LRU eviction, set_cache_budget(), memory_bytes(), and try_release_all_for_oom().
    {
        bundle->set_cache_budget(512);  // holds at most 2 x 256-byte blocks
        expect_eq(bundle->cache_budget(), size_t(512), "set_cache_budget updates budget");
        std::vector<uint8_t> got(member_a.size());
        auto ef = bundle->open_entry(*bundle->find_entry("CAB-aaa/sub/data.bin"));
        expect(ef->read(0, got.data(), got.size()) && got == member_a, "read across blocks with 2-block LRU budget");
        expect(bundle->cached_blocks() <= 2 && bundle->cache_bytes() <= 512, "LRU cache respects 512-byte budget");
        expect(bundle->memory_bytes().requested > 0, "memory_bytes reports non-zero bundle footprint");

        const size_t freed = Bundle::try_release_all_for_oom();
        expect(freed > 0 && bundle->cached_blocks() == 0 && bundle->cache_bytes() == 0,
               "try_release_all_for_oom evicts all cached blocks and reports freed bytes");
    }

    // 3. ScopedBoost: nesting, move ctor/assign, newly opened bundles inherit boost, custom steady budget preserved.
    {
        bundle->set_cache_budget(768);
        const size_t boost1 = Bundle::kDefaultCacheBytes + 4096;
        const size_t boost2 = Bundle::kDefaultCacheBytes + 8192;
        std::shared_ptr<Bundle> inner_bundle;
        {
            Bundle::ScopedBoost b1(boost1);
            expect_eq(bundle->cache_budget(), boost1, "ScopedBoost raises open bundle budget");
            Bundle::ScopedBoost b_moved(std::move(b1));
            Bundle::ScopedBoost b_assigned;
            b_assigned = std::move(b_moved);
            {
                Bundle::ScopedBoost b2(boost2);
                expect_eq(bundle->cache_budget(), boost2, "nested ScopedBoost raises budget to max");
                inner_bundle = Bundle::open(std::make_shared<MemoryFile>(bbytes), &err);
                expect(inner_bundle && inner_bundle->cache_budget() == boost2,
                       "bundle opened during active ScopedBoost inherits boosted budget");
            }
            // Outer boost still active -> budget stays boosted until outermost boost exits.
            expect_eq(bundle->cache_budget(), boost2, "exiting inner boost keeps outer boost active");
        }
        expect_eq(bundle->cache_budget(), size_t(768), "exiting outermost boost restores custom steady budget");
        expect_eq(inner_bundle->cache_budget(), Bundle::kDefaultCacheBytes,
                  "exiting outermost boost restores default steady budget for inner bundle");
    }

    // 4. open_entry() keeps bundle alive after caller drops its shared_ptr<Bundle>.
    {
        std::unique_ptr<IFile> orphan_entry;
        {
            auto tmp = Bundle::open(std::make_shared<MemoryFile>(bbytes), &err);
            expect(tmp != nullptr, "temp bundle opened");
            orphan_entry = tmp->open_entry(*tmp->find_entry("stream.resS"));
        }
        std::vector<uint8_t> got(member_b.size());
        expect(orphan_entry->read(0, got.data(), got.size()) && got == member_b,
               "EntryFile stays readable after caller drops shared_ptr<Bundle>");
    }

    // 5. AssetDatabase auto-mount of data.unity3d, loose overlay precedence, stream reads, and corrupt fallback.
    {
        const fs::path root = fs::temp_directory_path() / "radical_bundle_assetdb_test";
        std::error_code ec;
        fs::remove_all(root, ec);
        fs::create_directories(root);

        auto write_bin = [](const fs::path& p, const std::vector<uint8_t>& d) {
            std::ofstream out(p, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(d.data()), static_cast<std::streamsize>(d.size()));
        };

        TypeTree t0 = make_sample_tree(false);
        TypeTree t1 = make_monobehaviour_tree();
        std::vector<uint8_t> sf_bytes = build_v22_serialized_file(
            t0, t1, {{100, 0, encode_sample_object("BundledObj", true, 1, 2, 0, 0, {}, {}, 42)}});
        std::vector<uint8_t> stream_bytes = {'B', 'U', 'N', 'D', 'L', 'E', 'D', '!'};
        std::vector<uint8_t> loose_override = {'L', 'O', 'O', 'S', 'E', '!'};

        const std::vector<uint8_t> data_bundle = build_unityfs_lz4_bundle(
            {
                {"CAB-game/level0", 4, sf_bytes},
                {"CAB-game/shared.resS", 0, stream_bytes},
                {"CAB-game/override.resS", 0, stream_bytes},
            },
            256, true, true);
        write_bin(root / "data.unity3d", data_bundle);
        write_bin(root / "override.resS", loose_override);

        StdFileSystem sfs;
        AssetDatabase db(sfs, root.string(), "");
        expect(db.has_file("level0"), "AssetDatabase::has_file finds member inside data.unity3d");
        expect(db.has_file("shared.resS"), "AssetDatabase::has_file finds stream inside data.unity3d");
        SerializedFile* sf = db.file("level0");
        expect(sf != nullptr && sf->find(100) != nullptr, "AssetDatabase::file opens SerializedFile from data.unity3d");

        uint8_t range[8] = {};
        unity::StreamRef sr_shared{"shared.resS", 0, stream_bytes.size()};
        expect(db.read_stream_range(sr_shared, 2, range, 4) && std::memcmp(range, "NDLE", 4) == 0,
               "AssetDatabase::read_stream_range reads bundled stream slice");
        // Loose file on disk must take precedence over identically named entry inside data.unity3d.
        unity::StreamRef sr_override{"override.resS", 0, loose_override.size()};
        expect(db.read_stream_range(sr_override, 0, range, 5) && std::memcmp(range, "LOOSE", 5) == 0,
               "AssetDatabase prefers loose file over data.unity3d entry");
        expect(db.memory_stats().data_bundle.requested > 0, "AssetDatabase::memory_stats accounts for data_bundle");

        // Corrupt data.unity3d falls back cleanly without failing construction or lookups.
        const fs::path bad_root = root / "corrupt";
        fs::create_directories(bad_root);
        write_bin(bad_root / "data.unity3d", {'N', 'O', 'T', 'A', 'B', 'U', 'N', 'D', 'L', 'E'});
        AssetDatabase bad_db(sfs, bad_root.string(), "");
        expect(!bad_db.has_file("level0"),
               "AssetDatabase falls back cleanly when data.unity3d is corrupt");

        fs::remove_all(root, ec);
    }
}

void test_malformed_bounds() {
    std::string err;

    // 1. SerializedFile malformed headers & metadata.
    {
        // Too small (< 20 bytes).
        std::vector<uint8_t> tiny(12, 0);
        MemoryFile f_tiny(tiny);
        expect(!SerializedFile::looks_serialized(f_tiny), "12-byte buffer fails looks_serialized");
        expect(SerializedFile::open(std::make_unique<MemoryFile>(tiny), "tiny", nullptr, &err) == nullptr,
               "12-byte buffer fails SerializedFile::open");

        // Truncated v22 header (< 48 bytes).
        ByteWriter trunc_v22(true);
        trunc_v22.u32(0); trunc_v22.u32(0); trunc_v22.u32(22); trunc_v22.u32(0); trunc_v22.u32(0);
        trunc_v22.buf.resize(32, 0);
        expect(SerializedFile::open(std::make_unique<MemoryFile>(trunc_v22.buf), "trunc22", nullptr, &err) == nullptr,
               "truncated v22 header rejected");

        // metadata_size exceeding file size.
        ByteWriter bad_meta(true);
        bad_meta.u32(0); bad_meta.u32(0); bad_meta.u32(22); bad_meta.u32(0); bad_meta.u32(0);
        bad_meta.u32(99999);  // metadata_size
        bad_meta.u64(64);     // file_size
        bad_meta.u64(64);     // data_offset
        bad_meta.u64(0);
        bad_meta.buf.resize(64, 0);
        expect(SerializedFile::open(std::make_unique<MemoryFile>(bad_meta.buf), "badmeta", nullptr, &err) == nullptr,
               "metadata_size past EOF rejected");

        // Object start uint64_t wraparound (data_offset + start overflows uint64_t back inside file size!).
        TypeTree t0 = make_sample_tree(false);
        TypeTree t1 = make_monobehaviour_tree();
        std::vector<uint8_t> valid = build_v22_serialized_file(t0, t1, {{1, 0, encode_sample_object("A", true, 1, 2, 0, 0, {}, {}, 3)}});
        // Locate object 0's start offset in metadata: overwrite object 0's u64 rel_offset to UINT64_MAX - 8.
        // Instead of fragile offset patching, build directly with bad start.
        ByteWriter m(false);
        m.buf.resize(48, 0);
        m.cstr("6000.0.60f1");
        m.i32(19);
        m.boolean(false);  // no type trees (simple)
        m.i32(1);          // 1 type
        m.i32(1001); m.boolean(false); m.i16(-1);
        uint8_t h16[16] = {};
        m.raw(h16, 16);
        m.i32(1);          // 1 object
        m.align(4);
        m.i64(1);          // path_id
        m.u64(std::numeric_limits<uint64_t>::max() - 8);  // wraps around when added to data_offset >= 48!
        m.u32(4);          // size
        m.i32(0);          // type_index
        m.i32(0); m.i32(0); m.i32(0); m.cstr("");
        uint32_t msz = static_cast<uint32_t>(m.buf.size() - 48);
        m.align(16);
        uint64_t doff = m.buf.size();
        m.u32(0x12345678);
        uint64_t tsz = m.buf.size();
        ByteWriter hdr(true);
        hdr.u32(0); hdr.u32(0); hdr.u32(22); hdr.u32(0); hdr.u32(0);
        hdr.u32(msz); hdr.u64(tsz); hdr.u64(doff); hdr.u64(0);
        std::memcpy(m.buf.data(), hdr.buf.data(), 48);
        expect(SerializedFile::open(std::make_unique<MemoryFile>(m.buf), "wrap-offset", nullptr, &err) == nullptr,
               "object start uint64_t overflow rejected");

        // Negative object_count and out-of-range type_index.
        {
            ByteWriter bad_cnt(false);
            bad_cnt.buf.resize(48, 0);
            bad_cnt.cstr("6000.0.60f1");
            bad_cnt.i32(19);
            bad_cnt.boolean(false);
            bad_cnt.i32(0);   // 0 types
            bad_cnt.i32(-5);  // negative object count
            uint32_t m2 = static_cast<uint32_t>(bad_cnt.buf.size() - 48);
            uint64_t t2 = bad_cnt.buf.size();
            ByteWriter h2(true);
            h2.u32(0); h2.u32(0); h2.u32(22); h2.u32(0); h2.u32(0);
            h2.u32(m2); h2.u64(t2); h2.u64(t2); h2.u64(0);
            std::memcpy(bad_cnt.buf.data(), h2.buf.data(), 48);
            expect(SerializedFile::open(std::make_unique<MemoryFile>(bad_cnt.buf), "neg-obj", nullptr, &err) == nullptr,
                   "negative object_count rejected");
        }
        {
            ByteWriter bad_ti(false);
            bad_ti.buf.resize(48, 0);
            bad_ti.cstr("6000.0.60f1");
            bad_ti.i32(19);
            bad_ti.boolean(false);
            bad_ti.i32(0);   // 0 types
            bad_ti.i32(1);   // 1 object
            bad_ti.align(4);
            bad_ti.i64(1); bad_ti.u64(0); bad_ti.u32(0); bad_ti.i32(0);  // type_index 0 out of range
            bad_ti.i32(0); bad_ti.i32(0); bad_ti.i32(0); bad_ti.cstr("");
            uint32_t m3 = static_cast<uint32_t>(bad_ti.buf.size() - 48);
            uint64_t t3 = bad_ti.buf.size();
            ByteWriter h3(true);
            h3.u32(0); h3.u32(0); h3.u32(22); h3.u32(0); h3.u32(0);
            h3.u32(m3); h3.u64(t3); h3.u64(t3); h3.u64(0);
            std::memcpy(bad_ti.buf.data(), h3.buf.data(), 48);
            expect(SerializedFile::open(std::make_unique<MemoryFile>(bad_ti.buf), "bad-ti", nullptr, &err) == nullptr,
                   "out-of-range object type_index rejected");
        }
    }

    // 2. Malformed TypeTree blobs & level invariants.
    {
        TypeTree out;
        // Zero / negative node_count or string_size.
        ByteWriter bw(false);
        bw.i32(0); bw.i32(0);
        ByteReader r0(bw.buf.data(), bw.buf.size(), false);
        expect(!TypeTree::parse_blob(r0, 22, nullptr, out), "TypeTree::parse_blob rejects node_count == 0");

        bw.buf.clear();
        bw.i32(1); bw.i32(-4);
        ByteReader r1(bw.buf.data(), bw.buf.size(), false);
        expect(!TypeTree::parse_blob(r1, 22, nullptr, out), "TypeTree::parse_blob rejects negative string_size");

        // Declared node_count * 32 exceeds remaining bytes.
        bw.buf.clear();
        bw.i32(100); bw.i32(0);
        ByteReader r2(bw.buf.data(), bw.buf.size(), false);
        expect(!TypeTree::parse_blob(r2, 22, nullptr, out), "TypeTree::parse_blob rejects truncated nodes");

        // Malformed level jump (0 -> 2) and second root (0 -> 1 -> 0).
        TypeTree bad_jump;
        bad_jump.add_node(0, "Root", "Base", -1, 0, 1, 0);
        bad_jump.add_node(2, "int", "x", 4, 0, 1, 0);
        expect(!bad_jump.finish(), "TypeTree::finish rejects level jump 0 -> 2");

        TypeTree two_roots;
        two_roots.add_node(0, "Root", "Base", -1, 0, 1, 0);
        two_roots.add_node(1, "int", "x", 4, 0, 1, 0);
        two_roots.add_node(0, "Root2", "Base2", -1, 0, 1, 0);
        expect(!two_roots.finish(), "TypeTree::finish rejects second root node");
    }

    // 3. Malformed UnityFS Bundles.
    {
        // Bad signature.
        std::vector<uint8_t> not_bundle = {'N', 'o', 't', 'U', 'n', 'i', 't', 'y', 0, 0};
        auto mf = std::make_shared<MemoryFile>(not_bundle);
        expect(!Bundle::is_bundle(*mf), "non-UnityFS fails is_bundle");
        expect(Bundle::open(mf, &err) == nullptr, "non-UnityFS fails Bundle::open");

        // kBlocksInfoAtEnd with info_compressed > file.size() (must not underflow uint64_t or over-allocate).
        ByteWriter underflow(true);
        underflow.cstr("UnityFS");
        underflow.u32(7);
        underflow.cstr("5.x.x");
        underflow.cstr("6000.0.60f1");
        underflow.u64(64);          // total
        underflow.u32(10000);       // info_compressed > file.size()
        underflow.u32(0x7FFFFFFFu); // huge info_size
        underflow.u32(2u | 0x80u);  // LZ4 + kBlocksInfoAtEnd
        underflow.align(16);
        underflow.buf.resize(64, 0);
        expect(Bundle::open(std::make_shared<MemoryFile>(underflow.buf), &err) == nullptr,
               "bundle rejects info_compressed > file.size() and huge info_size without underflow/OOM");

        // Unsupported compression method (LZMA = 1).
        ByteWriter lzma(true);
        lzma.cstr("UnityFS");
        lzma.u32(7);
        lzma.cstr("5.x.x");
        lzma.cstr("6000.0.60f1");
        lzma.u64(64);
        lzma.u32(8);
        lzma.u32(16);
        lzma.u32(1u);  // LZMA
        lzma.align(16);
        lzma.buf.resize(64, 0);
        expect(Bundle::open(std::make_shared<MemoryFile>(lzma.buf), &err) == nullptr,
               "bundle rejects unsupported LZMA blocks info");

        // Blocks info with entry extending past uncompressed block stream.
        ByteWriter bad_entry_info(true);
        uint8_t z16[16] = {};
        bad_entry_info.raw(z16, 16);
        bad_entry_info.i32(1);
        bad_entry_info.u32(16); bad_entry_info.u32(16); bad_entry_info.u16(0);  // 1 uncompressed 16-byte block
        bad_entry_info.i32(1);
        bad_entry_info.u64(8); bad_entry_info.u64(32); bad_entry_info.u32(0); bad_entry_info.cstr("oob");  // 8+32 > 16
        ByteWriter bad_ent_bun(true);
        bad_ent_bun.cstr("UnityFS");
        bad_ent_bun.u32(7);
        bad_ent_bun.cstr("5.x.x");
        bad_ent_bun.cstr("6000.0.60f1");
        const size_t sz_pos = bad_ent_bun.buf.size();
        bad_ent_bun.u64(0);
        bad_ent_bun.u32(static_cast<uint32_t>(bad_entry_info.buf.size()));
        bad_ent_bun.u32(static_cast<uint32_t>(bad_entry_info.buf.size()));
        bad_ent_bun.u32(0);  // uncompressed
        bad_ent_bun.align(16);
        bad_ent_bun.raw(bad_entry_info.buf.data(), bad_entry_info.buf.size());
        bad_ent_bun.raw(z16, 16);
        uint64_t btot = bad_ent_bun.buf.size();
        for (int i = 0; i < 8; ++i) bad_ent_bun.buf[sz_pos + i] = static_cast<uint8_t>(btot >> (56 - i * 8));
        expect(Bundle::open(std::make_shared<MemoryFile>(bad_ent_bun.buf), &err) == nullptr,
               "bundle rejects entry extending past uncompressed block stream");
    }

    // 4. Program::run() and walk() malformed-length & truncation checks.
    {
        TypeTree t0 = make_sample_tree(false);
        auto prog = Program::compile(t0, kAssetTable, nullptr);

        // Truncated right after m_UnknownBeforeA.
        ByteWriter trunc(false);
        trunc.i32(1);
        {
            DecodedAsset out;
            ByteReader r(trunc.buf.data(), trunc.buf.size(), false);
            expect(!prog->run(r, &out, 0), "Program::run rejects truncated payload");
            Value v;
            ByteReader wr(trunc.buf.data(), trunc.buf.size(), false);
            expect(!walk(t0, wr, v).ok, "walk() rejects truncated payload");
        }

        // Negative string length (-1) in m_Name.
        ByteWriter neg_str(false);
        neg_str.i32(0); neg_str.f32(0);
        neg_str.i32(-1);
        {
            DecodedAsset out;
            ByteReader r(neg_str.buf.data(), neg_str.buf.size(), false);
            expect(!prog->run(r, &out, 0), "Program::run rejects negative string length");
            Value v;
            ByteReader wr(neg_str.buf.data(), neg_str.buf.size(), false);
            expect(!walk(t0, wr, v).ok, "walk() rejects negative string length");
        }

        // Huge string length (0x7FFFFFFF) exceeding remaining bytes.
        ByteWriter huge_str(false);
        huge_str.i32(0); huge_str.f32(0);
        huge_str.i32(0x7FFFFFFF);
        {
            DecodedAsset out;
            ByteReader r(huge_str.buf.data(), huge_str.buf.size(), false);
            expect(!prog->run(r, &out, 0), "Program::run rejects huge string length exceeding remaining");
            Value v;
            ByteReader wr(huge_str.buf.data(), huge_str.buf.size(), false);
            expect(!walk(t0, wr, v).ok, "walk() rejects huge string length exceeding remaining");
        }

        // Huge array length (0x7FFFFFFF) in m_Items.
        ByteWriter huge_arr(false);
        huge_arr.i32(0); huge_arr.f32(0);       // unknown before
        huge_arr.aligned_string("ok");          // m_Name
        huge_arr.aligned_string("skip");        // m_UnknownStr
        huge_arr.i32(0);                        // m_UnknownInts
        huge_arr.boolean(false); huge_arr.align(4);
        huge_arr.aligned_string("s");           // m_UnknownSub.note
        huge_arr.boolean(true); huge_arr.align(4);
        huge_arr.i16(1); huge_arr.align(4);
        huge_arr.i32(2);                        // m_RenamedValue
        huge_arr.f32(0); huge_arr.f32(0);       // m_Pos
        huge_arr.i32(0x7FFFFFFF);               // m_Items.size (malformed!)
        {
            DecodedAsset out;
            ByteReader r(huge_arr.buf.data(), huge_arr.buf.size(), false);
            expect(!prog->run(r, &out, 0), "Program::run rejects huge array count without allocating");
            Value v;
            ByteReader wr(huge_arr.buf.data(), huge_arr.buf.size(), false);
            expect(!walk(t0, wr, v).ok, "walk() rejects huge array count without allocating");
        }
    }
}

void test_skip_node_aligned_scalar_vectors() {
    // Regression test: skip_node() and walk() on vectors whose sub-4-byte scalar elements carry kAlignFlag
    // (each element occupies 4 bytes on disk). Skipping or walking must preserve alignment for subsequent fields.
    TypeTree t;
    t.class_id = 1002;
    t.add_node(0, "AlignedVecTest", "Base", -1, 0, 1, 0);
    // Vector of aligned bool elements (1 byte + 3 pad per element).
    t.add_node(1, "vector", "m_AlignedBools", -1, 0, 1, 0);
    t.add_node(2, "Array", "Array", -1, 0, 1, 0);
    t.add_node(3, "int", "size", 4, 0, 1, 0);
    t.add_node(3, "bool", "data", 1, kAlignFlag, 1, 0);
    // Vector of aligned UInt8 elements (1 byte + 3 pad per element).
    t.add_node(1, "vector", "m_AlignedBytes", -1, 0, 1, 0);
    t.add_node(2, "Array", "Array", -1, 0, 1, 0);
    t.add_node(3, "int", "size", 4, 0, 1, 0);
    t.add_node(3, "UInt8", "data", 1, kAlignFlag, 1, 0);
    // Vector of aligned SInt16 elements (2 bytes + 2 pad per element).
    t.add_node(1, "vector", "m_AlignedShorts", -1, 0, 1, 0);
    t.add_node(2, "Array", "Array", -1, 0, 1, 0);
    t.add_node(3, "int", "size", 4, 0, 1, 0);
    t.add_node(3, "SInt16", "data", 2, kAlignFlag, 1, 0);
    // Bound sentinel field after all three aligned vectors.
    t.add_node(1, "int", "m_Sentinel", 4, 0, 1, 0);
    expect(t.finish(), "aligned scalar vector tree finishes");

    ByteWriter w(false);
    // 3 aligned bools: 4 + 3*4 = 16 bytes
    w.i32(3);
    w.boolean(true);  w.align(4);
    w.boolean(false); w.align(4);
    w.boolean(true);  w.align(4);
    // 3 aligned UInt8s: 4 + 3*4 = 16 bytes
    w.i32(3);
    w.u8(0x11); w.align(4);
    w.u8(0x22); w.align(4);
    w.u8(0x33); w.align(4);
    // 3 aligned SInt16s: 4 + 3*4 = 16 bytes
    w.i32(3);
    w.i16(100);  w.align(4);
    w.i16(-200); w.align(4);
    w.i16(300);  w.align(4);
    // Trailing sentinel
    w.i32(0x13572468);

    // 1. Direct skip_node() across root consumes exact buffer size.
    {
        ByteReader r(w.buf.data(), w.buf.size(), false);
        expect(skip_node(t, 0, r) && r.pos() == w.buf.size(),
               "skip_node() on aligned bool/UInt8/SInt16 vectors preserves stream alignment");
    }

    // 2. Program::run() skipping all three unknown aligned scalar vectors reads m_Sentinel accurately.
    {
        struct Out { int32_t sentinel = 0; };
        static const Field kFields[] = {
            {"m_Sentinel", FieldKind::I32, offsetof(Out, sentinel), nullptr, nullptr, false},
        };
        static const FieldTable kTable{"AlignedVecTest", kFields, 1};
        auto prog = Program::compile(t, kTable, nullptr);
        expect(prog != nullptr, "Program::compile succeeds with unknown aligned scalar vectors");
        Out out;
        ByteReader r(w.buf.data(), w.buf.size(), false);
        expect(prog->run(r, &out, 0) && out.sentinel == 0x13572468 && r.pos() == w.buf.size(),
               "Program::run() skipping aligned bool/UInt8/SInt16 vectors reads trailing m_Sentinel");
    }

    // 3. walk() also respects element-level alignment on UInt8 vectors and reads m_Sentinel accurately.
    {
        Value v;
        ByteReader r(w.buf.data(), w.buf.size(), false);
        WalkResult wr = walk(t, r, v);
        const Value* sentinel = v.field(t, "m_Sentinel");
        const Value* bytes_vec = v.field(t, "m_AlignedBytes");
        expect(wr.ok && wr.consumed == w.buf.size() && sentinel && sentinel->i == 0x13572468 &&
                   bytes_vec && bytes_vec->kind == Value::Kind::Array && bytes_vec->items.size() == 3 &&
                   bytes_vec->items[0].u == 0x11 && bytes_vec->items[1].u == 0x22 && bytes_vec->items[2].u == 0x33,
               "walk() on aligned UInt8 vector preserves per-element alignment and reads m_Sentinel");
    }
}

// Counting IFile wrapper for testing Bundle coalesced read-ahead and random-seek behavior.
struct CountingBundleFile : IFile {
    std::vector<uint8_t> data;
    mutable std::mutex mu;
    mutable size_t read_calls = 0;
    mutable uint64_t bytes_read = 0;
    mutable size_t last_read_len = 0;

    explicit CountingBundleFile(std::vector<uint8_t> d) : data(std::move(d)) {}
    uint64_t size() const override { return data.size(); }
    bool concurrent_reads() const override { return true; }
    bool read(uint64_t offset, void* dst, size_t len) override {
        if (offset > data.size() || len > data.size() - offset) return false;
        if (len > 0) std::memcpy(dst, data.data() + offset, len);
        std::lock_guard<std::mutex> lk(mu);
        read_calls++;
        bytes_read += len;
        last_read_len = len;
        return true;
    }
    void reset_counts() {
        std::lock_guard<std::mutex> lk(mu);
        read_calls = 0;
        bytes_read = 0;
        last_read_len = 0;
    }
};

void test_bundle_coalesced_read_ahead_and_self_cached() {
    // 32 x 32 KiB LZ4 blocks (1 MiB uncompressed, compressible structured data).
    constexpr size_t kBlockSize = 32 * 1024;
    constexpr size_t kNumBlocks = 32;
    constexpr size_t kTotalBytes = kBlockSize * kNumBlocks;
    std::vector<uint8_t> payload(kTotalBytes);
    for (size_t i = 0; i < kTotalBytes; ++i) {
        // Compressible yet unique per 64-byte stripe and per block.
        const uint32_t blk = uint32_t(i / kBlockSize);
        const uint32_t word = uint32_t((i % kBlockSize) / 16);
        payload[i] = static_cast<uint8_t>((blk * 37u + word * 13u + (i & 3u)) & 0xFFu);
    }

    // Also embed a small valid v22 SerializedFile member to verify self_cached() bypasses BlockCache.
    TypeTree t0 = make_sample_tree();
    TypeTree t1 = make_monobehaviour_tree();
    std::vector<uint8_t> sf_bytes = build_v22_serialized_file(
        t0, t1,
        {{100, 0, encode_sample_object("BundledObj", true, 42, 99, 1.0f, 2.0f, {{1, "a"}}, {7, 8}, 12345)}});

    std::vector<uint8_t> bbytes = build_unityfs_lz4_bundle(
        {{"big.bin", 0, payload}, {"CAB-selfcached", 4, sf_bytes}}, kBlockSize, true, true);

    // 1. Sequential block-by-block reads under scene-load cache budget (16 MiB) coalesce into far
    //    fewer underlying read() calls.
    {
        auto backing = std::make_shared<CountingBundleFile>(bbytes);
        std::string err;
        auto bundle = Bundle::open(backing, &err);
        expect(bundle != nullptr, "coalesce: Bundle::open succeeded");
        if (!bundle) return;
        bundle->set_cache_budget(16u << 20);  // scene-load cache budget
        backing->reset_counts();

        const Bundle::Entry* big = bundle->find_entry("big.bin");
        expect(big != nullptr && big->size == kTotalBytes, "coalesce: found big.bin entry");
        auto entry_file = bundle->open_entry(*big);
        expect(entry_file != nullptr && entry_file->self_cached(), "coalesce: EntryFile reports self_cached() == true");

        std::vector<uint8_t> got(kTotalBytes);
        bool all_ok = true;
        // Read sequentially in 4 KiB chunks (256 calls spanning 32 blocks + EOF boundary).
        constexpr size_t kStep = 4096;
        for (size_t off = 0; off < kTotalBytes; off += kStep) {
            if (!entry_file->read(off, got.data() + off, kStep)) {
                all_ok = false;
                break;
            }
        }
        expect(all_ok && got == payload, "coalesce: sequential 4 KiB reads match payload byte-for-byte through EOF");
        // Without coalescing: 32 read() calls. With exponential coalescing (1 + 2 + 4 + 8 + 16 + 1): <= 8 calls!
        expect(backing->read_calls <= 8 && backing->read_calls >= 1,
               "coalesce: sequential 32-block scan reduced underlying read() calls to <= 8");
    }

    // 2. Single large multi-block read_stream() coalesces immediately using hint_end_block.
    {
        auto backing = std::make_shared<CountingBundleFile>(bbytes);
        std::string err;
        auto bundle = Bundle::open(backing, &err);
        expect(bundle != nullptr, "coalesce multi-block: open succeeded");
        if (!bundle) return;
        bundle->set_cache_budget(4u << 20);
        backing->reset_counts();

        const size_t span = 12 * kBlockSize;
        std::vector<uint8_t> got(span);
        expect(bundle->read_stream(2 * kBlockSize + 123, got.data(), span),
               "coalesce multi-block: read_stream across 13 blocks succeeded");
        expect(std::memcmp(got.data(), payload.data() + 2 * kBlockSize + 123, span) == 0,
               "coalesce multi-block: data matches byte-for-byte");
        expect(backing->read_calls <= 2,
               "coalesce multi-block: 13-block single read_stream issued <= 2 underlying read() calls");
    }

    // 3. Random seeks do NOT over-read (count == 1 block per non-sequential seek).
    {
        auto backing = std::make_shared<CountingBundleFile>(bbytes);
        std::string err;
        auto bundle = Bundle::open(backing, &err);
        expect(bundle != nullptr, "random seek: open succeeded");
        if (!bundle) return;
        bundle->set_cache_budget(4u << 20);
        backing->reset_counts();

        const size_t jumps[] = {25, 3, 19, 7, 30, 12};
        uint64_t expected_comp = 0;
        bool ok = true;
        for (size_t bidx : jumps) {
            expected_comp += bundle->blocks()[bidx].compressed_size;
            uint8_t buf[64];
            if (!bundle->read_stream(bidx * kBlockSize + 17, buf, sizeof buf) ||
                std::memcmp(buf, payload.data() + bidx * kBlockSize + 17, sizeof buf) != 0) {
                ok = false;
                break;
            }
        }
        expect(ok, "random seek: all random block reads returned exact bytes");
        expect(backing->read_calls == 6 && backing->bytes_read == expected_comp,
               "random seek: zero read-ahead over-read (exact single-block compressed bytes per seek)");
    }

    // 4. Tiny cache budget (1 block) stays safe with no self-eviction and exact parity at EOF.
    {
        auto backing = std::make_shared<CountingBundleFile>(bbytes);
        std::string err;
        auto bundle = Bundle::open(backing, &err);
        expect(bundle != nullptr, "tiny budget: open succeeded");
        if (!bundle) return;
        bundle->set_cache_budget(kBlockSize);
        std::vector<uint8_t> got(kTotalBytes);
        expect(bundle->read_stream(0, got.data(), kTotalBytes) && got == payload,
               "tiny budget: full stream read matches payload byte-for-byte without self-eviction");
        // EOF boundary past end must fail cleanly.
        uint8_t b = 0;
        expect(!bundle->read_stream(bundle->blocks().back().stream_offset + bundle->blocks().back().uncompressed_size,
                                    &b, 1),
               "tiny budget: read at exact EOF fails cleanly");
    }

    // 5. Thread safety: 4 concurrent threads reading sequential + random slices verify byte parity.
    {
        auto backing = std::make_shared<CountingBundleFile>(bbytes);
        std::string err;
        auto bundle = Bundle::open(backing, &err);
        expect(bundle != nullptr, "mt bundle: open succeeded");
        if (!bundle) return;
        bundle->set_cache_budget(512u << 10);  // force concurrent evictions + coalescing
        const Bundle::Entry* big = bundle->find_entry("big.bin");
        std::atomic<bool> failed{false};
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([&, t] {
                auto f = bundle->open_entry(*big);
                std::vector<uint8_t> tmp(8192);
                for (int round = 0; round < 3; ++round) {
                    if ((t & 1) == 0) {
                        for (size_t off = 0; off < kTotalBytes; off += tmp.size()) {
                            if (!f->read(off, tmp.data(), tmp.size()) ||
                                std::memcmp(tmp.data(), payload.data() + off, tmp.size()) != 0) {
                                failed.store(true);
                                return;
                            }
                        }
                    } else {
                        for (size_t i = 0; i < 64; ++i) {
                            const size_t off = ((i * 73u + size_t(t) * 19u + size_t(round) * 7u) % (kTotalBytes / 1024 - 8)) * 1024;
                            if (!f->read(off, tmp.data(), tmp.size()) ||
                                std::memcmp(tmp.data(), payload.data() + off, tmp.size()) != 0) {
                                failed.store(true);
                                return;
                            }
                        }
                    }
                }
            });
        }
        for (auto& th : threads) th.join();
        expect(!failed.load(), "mt bundle: 4 concurrent sequential+random readers matched payload byte-for-byte");
    }

    // 6. SerializedFile opened from a Bundle reports is_self_cached() and bypasses BlockCache (no double-caching).
    {
        auto backing = std::make_shared<CountingBundleFile>(bbytes);
        std::string err;
        auto bundle = Bundle::open(backing, &err);
        expect(bundle != nullptr, "self_cached sf: bundle open succeeded");
        if (!bundle) return;
        const Bundle::Entry* e = bundle->find_entry("CAB-selfcached");
        expect(e != nullptr, "self_cached sf: found CAB-selfcached entry");
        auto sf = SerializedFile::open(bundle->open_entry(*e), "CAB-selfcached", nullptr, &err);
        expect(sf != nullptr && sf->is_self_cached(), "self_cached sf: SerializedFile reports is_self_cached() == true");
        if (sf) {
            const ObjectInfo* oi = sf->find(100);
            expect(oi != nullptr, "self_cached sf: found object 100");
            std::vector<uint8_t> raw;
            expect(oi && sf->read_object(*oi, raw) && !raw.empty(),
                   "self_cached sf: read_object succeeded directly from Bundle");
            const SerializedFile::MemoryStats ms = sf->memory_stats();
            expect(!ms.has_read_cache && ms.read_cache.requested == 0,
                   "self_cached sf: zero blocks stored in shared BlockCache (no double-caching)");
        }
        // 7. boost_for_frame() / end_frame_boost() idempotency and nesting with ScopedBoost.
        const size_t steady_before = bundle->cache_budget();
        Bundle::boost_for_frame();
        Bundle::boost_for_frame();  // idempotent
        expect(bundle->cache_budget() >= Bundle::kSceneLoadCacheBytes,
               "frame boost: raises bundle cache budget to scene-load size");
        {
            Bundle::ScopedBoost inner = Bundle::ScopedBoost::for_scene_load();
            Bundle::end_frame_boost();
            expect(bundle->cache_budget() >= Bundle::kSceneLoadCacheBytes,
                   "frame boost: inner ScopedBoost keeps budget elevated until scope exit");
        }
        expect(bundle->cache_budget() == steady_before,
               "frame boost: restores steady budget after both frame boost and ScopedBoost end");
    }

    // 8. Steady-state (4 MiB) sequential single-block reads suppress speculative read-ahead (zero over-read).
    {
        auto backing = std::make_shared<CountingBundleFile>(bbytes);
        std::string err;
        auto bundle = Bundle::open(backing, &err);
        expect(bundle != nullptr, "steady suppress: open succeeded");
        if (!bundle) return;
        bundle->set_cache_budget(4u << 20);  // < 8 MiB -> speculative read-ahead off
        backing->reset_counts();

        uint64_t expected_comp = 0;
        bool ok = true;
        for (size_t bi = 0; bi < 12; ++bi) {
            expected_comp += bundle->blocks()[bi].compressed_size;
            uint8_t buf[64];
            if (!bundle->read_stream(bi * kBlockSize + 7, buf, sizeof buf) ||
                std::memcmp(buf, payload.data() + bi * kBlockSize + 7, sizeof buf) != 0) {
                ok = false;
                break;
            }
        }
        expect(ok, "steady suppress: sequential single-block reads match payload");
        expect(backing->read_calls == 12 && backing->bytes_read == expected_comp,
               "steady suppress: steady-state 4 MiB cache performs zero speculative over-reads");
    }

    // 9. Rolling demand coalescing across > 16 blocks under steady-state (4 MiB) budget.
    {
        auto backing = std::make_shared<CountingBundleFile>(bbytes);
        std::string err;
        auto bundle = Bundle::open(backing, &err);
        expect(bundle != nullptr, "rolling demand: open succeeded");
        if (!bundle) return;
        bundle->set_cache_budget(4u << 20);  // speculative off, demand coalescing active
        backing->reset_counts();

        std::vector<uint8_t> got(kTotalBytes);
        expect(bundle->read_stream(0, got.data(), kTotalBytes) && got == payload,
               "rolling demand: 32-block single read_stream matches payload byte-for-byte");
        // 32 blocks with kMaxCoalesceBlocks=16 -> 2 coalesced windows (<= 3 reads, NOT 1 + 16 = 17).
        expect(backing->read_calls <= 3 && backing->read_calls >= 2,
               "rolling demand: 32-block steady-state read coalesced all windows (<= 3 underlying reads)");
    }

    // 10. Injected short/failed coalesced read falls back cleanly to single-block read.
    {
        struct FailMultiBlockFile : public IFile {
            std::vector<uint8_t> data;
            size_t fail_above = SIZE_MAX;
            size_t failed_calls = 0;
            size_t ok_calls = 0;
            explicit FailMultiBlockFile(std::vector<uint8_t> d) : data(std::move(d)) {}
            uint64_t size() const override { return data.size(); }
            bool read(uint64_t offset, void* dst, size_t len) override {
                if (offset > data.size() || len > data.size() - offset) return false;
                if (len > fail_above) {
                    failed_calls++;
                    return false;
                }
                ok_calls++;
                if (len) std::memcpy(dst, data.data() + offset, len);
                return true;
            }
        };
        auto backing = std::make_shared<FailMultiBlockFile>(bbytes);
        std::string err;
        auto bundle = Bundle::open(backing, &err);
        expect(bundle != nullptr, "short-read fallback: open succeeded");
        if (!bundle) return;
        bundle->set_cache_budget(16u << 20);
        // Set threshold just above the largest single compressed block so every multi-block read fails.
        size_t max_single = 0;
        for (const auto& blk : bundle->blocks())
            if (blk.compressed_size > max_single) max_single = blk.compressed_size;
        backing->fail_above = max_single;
        backing->failed_calls = 0;
        backing->ok_calls = 0;

        std::vector<uint8_t> got(4 * kBlockSize);
        expect(bundle->read_stream(0, got.data(), got.size()) &&
                   std::memcmp(got.data(), payload.data(), got.size()) == 0,
               "short-read fallback: multi-block read still returns exact bytes via single-block fallback");
        expect(backing->failed_calls >= 1 && backing->ok_calls >= 4,
               "short-read fallback: triggered multi-block failure and recovered with single-block reads");
    }

    // 11. Speculative tail corruption does not break reading a valid requested block.
    {
        // First open intact bundle to locate block 2's compressed bytes in the file.
        auto probe_backing = std::make_shared<CountingBundleFile>(bbytes);
        std::string err;
        auto probe = Bundle::open(probe_backing, &err);
        expect(probe != nullptr && probe->blocks().size() >= 4, "corrupt tail: probe open succeeded");
        if (!probe || probe->blocks().size() < 4) return;
        std::vector<uint8_t> corrupted = bbytes;
        const Bundle::Block& b2 = probe->blocks()[2];
        // Corrupt block 2's LZ4 stream so decompressing block 2 fails (keep blocks 0 and 1 intact).
        if (b2.compressed_size > 0 && b2.file_offset + b2.compressed_size <= corrupted.size()) {
            std::memset(corrupted.data() + b2.file_offset, 0xFF, b2.compressed_size);
        }
        auto backing = std::make_shared<CountingBundleFile>(corrupted);
        auto bundle = Bundle::open(backing, &err);
        expect(bundle != nullptr, "corrupt tail: corrupted-tail bundle opened");
        if (!bundle) return;
        bundle->set_cache_budget(16u << 20);

        std::vector<uint8_t> b0(kBlockSize), b1(kBlockSize), b2_out(kBlockSize);
        // Sequential read of block 0 then block 1 triggers speculative read-ahead into corrupted block 2.
        expect(bundle->read_stream(0, b0.data(), kBlockSize) &&
                   std::memcmp(b0.data(), payload.data(), kBlockSize) == 0,
               "corrupt tail: block 0 reads cleanly");
        expect(bundle->read_stream(kBlockSize, b1.data(), kBlockSize) &&
                   std::memcmp(b1.data(), payload.data() + kBlockSize, kBlockSize) == 0,
               "corrupt tail: block 1 succeeds despite corrupt speculative block 2");
        expect(!bundle->read_stream(2 * kBlockSize, b2_out.data(), kBlockSize),
               "corrupt tail: directly reading corrupted block 2 fails cleanly");
    }
}

void test_large_uncompressed_and_mixed_unityfs_bundle() {
    auto pattern_byte = [](uint64_t pos) -> uint8_t {
        uint64_t x = pos ^ (pos >> 13) ^ (pos >> 27);
        return static_cast<uint8_t>((x * 131u + 17u) & 0xFFu);
    };

    // Procedural IFile representing a format-7 UnityFS bundle with a single large uncompressed block
    // computed on the fly, so an 80 MiB bundle uses < 1 KiB of RAM and runs in milliseconds.
    struct VirtualUncompressedBundleFile : public IFile {
        std::vector<uint8_t> prefix;
        uint64_t block_size = 0;
        std::function<uint8_t(uint64_t)> gen;
        mutable size_t read_calls = 0;

        VirtualUncompressedBundleFile(uint32_t blk_size, std::function<uint8_t(uint64_t)> fn)
            : block_size(blk_size), gen(std::move(fn)) {
            ByteWriter info(true);
            uint8_t z16[16] = {};
            info.raw(z16, 16);
            info.i32(1);  // 1 block
            info.u32(blk_size);
            info.u32(blk_size);
            info.u16(0);  // uncompressed
            info.i32(1);  // 1 entry
            info.u64(0);
            info.u64(blk_size);
            info.u32(0);
            info.cstr("CAB-large/huge.resS");

            ByteWriter hdr(true);
            hdr.cstr("UnityFS");
            hdr.u32(7);
            hdr.cstr("5.x.x");
            hdr.cstr("6000.0.60f1");
            const size_t total_pos = hdr.buf.size();
            hdr.u64(0);
            hdr.u32(static_cast<uint32_t>(info.buf.size()));
            hdr.u32(static_cast<uint32_t>(info.buf.size()));
            hdr.u32(0x40u | 0x200u);  // uncompressed blocks info, combined, kPaddingAtStart
            hdr.align(16);
            hdr.raw(info.buf.data(), info.buf.size());
            hdr.align(16);

            const uint64_t total = hdr.buf.size() + block_size;
            for (int i = 0; i < 8; ++i) hdr.buf[total_pos + i] = static_cast<uint8_t>(total >> (56 - i * 8));
            prefix = std::move(hdr.buf);
        }

        uint64_t size() const override { return prefix.size() + block_size; }
        bool concurrent_reads() const override { return true; }
        bool read(uint64_t offset, void* dst, size_t len) override {
            const uint64_t total = size();
            if (offset > total || len > total - offset) return false;
            read_calls++;
            auto* out = static_cast<uint8_t*>(dst);
            if (offset < prefix.size()) {
                const size_t take = static_cast<size_t>(std::min<uint64_t>(len, prefix.size() - offset));
                std::memcpy(out, prefix.data() + offset, take);
                out += take;
                offset += take;
                len -= take;
            }
            if (len > 0) {
                const uint64_t base = offset - prefix.size();
                for (size_t i = 0; i < len; ++i) out[i] = gen(base + i);
            }
            return true;
        }
    };

    // 1. 80 MiB (> 64 MiB) single uncompressed block: opens cleanly, reads accurately at start/middle/end,
    //    and bypasses cache_lru_ and packed_ completely (zero RAM overhead).
    {
        constexpr uint32_t kLargeSize = 80u << 20;
        auto vfile = std::make_shared<VirtualUncompressedBundleFile>(kLargeSize, pattern_byte);
        std::string err;
        auto bundle = Bundle::open(vfile, &err);
        expect(bundle != nullptr, "80 MiB uncompressed UnityFS bundle opens cleanly (" + err + ")");
        if (bundle) {
            expect_eq(bundle->stream_size(), uint64_t(kLargeSize), "80 MiB bundle stream_size");
            expect_eq(bundle->blocks().size(), size_t(1), "80 MiB bundle has 1 block");

            auto entry = bundle->open_entry(*bundle->find_entry("CAB-large/huge.resS"));
            expect(entry != nullptr && entry->size() == kLargeSize, "80 MiB bundle entry opened");
            expect(entry != nullptr && !entry->self_cached(),
                   "80 MiB uncompressed bundle entry reports self_cached() == false");

            const uint64_t offsets[] = {0, (40u << 20) + 123, uint64_t(kLargeSize) - 4096};
            std::vector<uint8_t> buf(4096);
            bool all_match = true;
            for (uint64_t off : offsets) {
                if (!bundle->read_stream(off, buf.data(), buf.size())) { all_match = false; break; }
                for (size_t i = 0; i < buf.size(); ++i) {
                    if (buf[i] != pattern_byte(off + i)) { all_match = false; break; }
                }
                if (!all_match) break;
                std::fill(buf.begin(), buf.end(), 0);
                if (!entry || !entry->read(off, buf.data(), buf.size())) { all_match = false; break; }
                for (size_t i = 0; i < buf.size(); ++i) {
                    if (buf[i] != pattern_byte(off + i)) { all_match = false; break; }
                }
                if (!all_match) break;
            }
            expect(all_match, "80 MiB uncompressed bundle start/middle/end slices match byte-for-byte");
            expect_eq(bundle->cached_blocks(), size_t(0), "80 MiB uncompressed reads keep cached_blocks() == 0");
            expect_eq(bundle->cache_bytes(), size_t(0), "80 MiB uncompressed reads keep cache_bytes() == 0");
            expect(bundle->memory_bytes().requested < (1u << 20),
                   "80 MiB uncompressed bundle memory footprint stays < 1 MiB (no packed_ or LRU allocation)");
        }
    }

    // 2. compute_uncompressed_crc32() on a multi-megabyte uncompressed block matches IEEE 802.3 CRC32
    //    while keeping cached_blocks() == 0.
    {
        constexpr uint32_t kCrcSize = (4u << 20) + 137u;
        auto vfile = std::make_shared<VirtualUncompressedBundleFile>(kCrcSize, pattern_byte);
        std::string err;
        auto bundle = Bundle::open(vfile, &err);
        expect(bundle != nullptr, "4 MiB uncompressed bundle opens for CRC32 test");
        if (bundle) {
            uint32_t table[256];
            for (uint32_t i = 0; i < 256; ++i) {
                uint32_t c = i;
                for (int b = 0; b < 8; ++b) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
                table[i] = c;
            }
            uint32_t expected_crc = 0xFFFFFFFFu;
            for (uint64_t pos = 0; pos < kCrcSize; ++pos) {
                expected_crc = table[(expected_crc ^ pattern_byte(pos)) & 0xFFu] ^ (expected_crc >> 8);
            }
            expected_crc ^= 0xFFFFFFFFu;

            uint32_t actual_crc = 0;
            expect(bundle->compute_uncompressed_crc32(actual_crc), "compute_uncompressed_crc32 succeeds");
            expect_eq(actual_crc, expected_crc, "compute_uncompressed_crc32 matches exact IEEE 802.3 CRC32");
            expect_eq(bundle->cached_blocks(), size_t(0), "CRC32 over uncompressed block keeps cached_blocks() == 0");
            expect_eq(bundle->cache_bytes(), size_t(0), "CRC32 over uncompressed block keeps cache_bytes() == 0");
        }
    }

    // 3. Mixed LZ4 + uncompressed + LZ4 blocks: reads across boundaries succeed, only compressed blocks
    //    enter cache_lru_, and compressed read-ahead / coalescing never pulls an uncompressed neighbor in.
    {
        constexpr size_t kLz4Size = 32u << 10;
        constexpr size_t kRawSize = 64u << 10;
        std::vector<uint8_t> b0(kLz4Size), b1(kRawSize), b2(kLz4Size);
        for (size_t i = 0; i < b0.size(); ++i) b0[i] = static_cast<uint8_t>((i * 11u + 3u) & 0xFFu);
        for (size_t i = 0; i < b1.size(); ++i) b1[i] = static_cast<uint8_t>((i * 29u + 7u) & 0xFFu);
        for (size_t i = 0; i < b2.size(); ++i) b2[i] = static_cast<uint8_t>((i * 47u + 13u) & 0xFFu);

        std::vector<uint8_t> expected;
        expected.reserve(b0.size() + b1.size() + b2.size());
        expected.insert(expected.end(), b0.begin(), b0.end());
        expected.insert(expected.end(), b1.begin(), b1.end());
        expected.insert(expected.end(), b2.begin(), b2.end());

        std::vector<uint8_t> c0 = lz4_compress_block(b0.data(), b0.size());
        std::vector<uint8_t> c2 = lz4_compress_block(b2.data(), b2.size());

        ByteWriter info(true);
        uint8_t z16[16] = {};
        info.raw(z16, 16);
        info.i32(3);
        info.u32(static_cast<uint32_t>(b0.size())); info.u32(static_cast<uint32_t>(c0.size())); info.u16(2);  // LZ4
        info.u32(static_cast<uint32_t>(b1.size())); info.u32(static_cast<uint32_t>(b1.size())); info.u16(0);  // Raw
        info.u32(static_cast<uint32_t>(b2.size())); info.u32(static_cast<uint32_t>(c2.size())); info.u16(2);  // LZ4
        info.i32(3);
        info.u64(0); info.u64(expected.size()); info.u32(0); info.cstr("CAB-mixed/all.bin");
        info.u64(0); info.u64(b0.size()); info.u32(0); info.cstr("CAB-mixed/lz4_only.bin");
        info.u64(b0.size()); info.u64(b1.size()); info.u32(0); info.cstr("CAB-mixed/raw_only.bin");

        std::vector<uint8_t> packed_info = lz4_compress_block(info.buf.data(), info.buf.size());
        ByteWriter out(true);
        out.cstr("UnityFS");
        out.u32(7);
        out.cstr("5.x.x");
        out.cstr("6000.0.60f1");
        const size_t total_pos = out.buf.size();
        out.u64(0);
        out.u32(static_cast<uint32_t>(packed_info.size()));
        out.u32(static_cast<uint32_t>(info.buf.size()));
        out.u32(2u | 0x40u | 0x200u);
        out.align(16);
        out.raw(packed_info.data(), packed_info.size());
        out.align(16);
        out.raw(c0.data(), c0.size());
        out.raw(b1.data(), b1.size());
        out.raw(c2.data(), c2.size());
        const uint64_t total = out.buf.size();
        for (int i = 0; i < 8; ++i) out.buf[total_pos + i] = static_cast<uint8_t>(total >> (56 - i * 8));

        std::string err;
        auto bundle = Bundle::open(std::make_shared<MemoryFile>(out.buf), &err);
        expect(bundle != nullptr, "mixed LZ4+uncompressed+LZ4 bundle opens cleanly (" + err + ")");
        if (bundle) {
            auto all_entry = bundle->open_entry(*bundle->find_entry("CAB-mixed/all.bin"));
            auto lz4_entry = bundle->open_entry(*bundle->find_entry("CAB-mixed/lz4_only.bin"));
            auto raw_entry = bundle->open_entry(*bundle->find_entry("CAB-mixed/raw_only.bin"));
            expect(all_entry != nullptr && all_entry->self_cached(),
                   "mixed bundle entry spanning LZ4+uncompressed reports self_cached() == true");
            expect(lz4_entry != nullptr && lz4_entry->self_cached(),
                   "LZ4-only entry reports self_cached() == true");
            expect(raw_entry != nullptr && !raw_entry->self_cached(),
                   "uncompressed-only entry in mixed bundle reports self_cached() == false");

            // Large budget enables both demand coalescing and speculative read-ahead.
            bundle->set_cache_budget(16u << 20);

            // Reading across Block 0 (LZ4) -> Block 1 (uncompressed) must NOT coalesce Block 1 into cache_lru_.
            std::vector<uint8_t> span01(kLz4Size + kRawSize);
            expect(bundle->read_stream(0, span01.data(), span01.size()) &&
                       std::memcmp(span01.data(), expected.data(), span01.size()) == 0,
                   "mixed bundle read spanning LZ4 -> uncompressed matches byte-for-byte");
            expect_eq(bundle->cached_blocks(), size_t(1),
                      "mixed bundle: compressed coalescing stopped before uncompressed neighbor (cached_blocks == 1)");
            expect_eq(bundle->cache_bytes(), kLz4Size,
                      "mixed bundle: cache_bytes equals only Block 0 LZ4 size");

            // Mid-block cross-boundary read starting mid-Block 0 (non-zero `in`), spanning all of
            // uncompressed Block 1, and ending mid-Block 2 (compressed -> uncompressed -> compressed).
            const size_t mid_start = kLz4Size / 2 + 137u;
            const size_t mid_end = kLz4Size + kRawSize + kLz4Size / 2 - 91u;
            std::vector<uint8_t> mid_got(mid_end - mid_start);
            expect(bundle->read_stream(mid_start, mid_got.data(), mid_got.size()) &&
                       std::memcmp(mid_got.data(), expected.data() + mid_start, mid_got.size()) == 0,
                   "mixed bundle mid-Block 0 -> all of Block 1 -> mid-Block 2 read matches byte-for-byte");

            // Also exercise non-zero `in` starting mid-Block 1 (uncompressed) into mid-Block 2 (LZ4).
            const size_t raw_mid_start = kLz4Size + 4096u + 73u;
            const size_t raw_mid_len = (kRawSize - 4096u - 73u) + 12345u;
            std::vector<uint8_t> raw_mid_got(raw_mid_len);
            expect(bundle->read_stream(raw_mid_start, raw_mid_got.data(), raw_mid_got.size()) &&
                       std::memcmp(raw_mid_got.data(), expected.data() + raw_mid_start, raw_mid_got.size()) == 0,
                   "mixed bundle mid-Block 1 (uncompressed) -> mid-Block 2 (LZ4) read matches byte-for-byte");

            // Reading across all 3 blocks caches only Block 0 and Block 2 (never uncompressed Block 1).
            std::vector<uint8_t> got(expected.size());
            expect(bundle->read_stream(0, got.data(), got.size()) && got == expected,
                   "mixed bundle full cross-boundary read matches byte-for-byte");
            expect_eq(bundle->cached_blocks(), size_t(2),
                      "mixed bundle: only the 2 compressed blocks are in cache_lru_");
            expect_eq(bundle->cache_bytes(), 2 * kLz4Size,
                      "mixed bundle: cache_bytes equals Block 0 + Block 2 only");
        }
    }

    // 4. Validation negative cases for block sizes and bounds.
    {
        auto make_raw_header_bundle = [](const std::vector<std::tuple<uint32_t, uint32_t, uint16_t>>& blks,
                                         size_t trailing_data_bytes, bool pad_start = false) {
            ByteWriter info(true);
            uint8_t z16[16] = {};
            info.raw(z16, 16);
            info.i32(static_cast<int32_t>(blks.size()));
            for (const auto& t : blks) {
                info.u32(std::get<0>(t));
                info.u32(std::get<1>(t));
                info.u16(std::get<2>(t));
            }
            info.i32(0);  // 0 entries
            ByteWriter out(true);
            out.cstr("UnityFS");
            out.u32(7);
            out.cstr("5.x.x");
            out.cstr("6000.0.60f1");
            const size_t total_pos = out.buf.size();
            out.u64(0);
            out.u32(static_cast<uint32_t>(info.buf.size()));
            out.u32(static_cast<uint32_t>(info.buf.size()));
            out.u32(0x40u | (pad_start ? 0x200u : 0u));
            out.align(16);
            out.raw(info.buf.data(), info.buf.size());
            out.buf.resize(out.buf.size() + trailing_data_bytes, 0);
            const uint64_t total = out.buf.size();
            for (int i = 0; i < 8; ++i) out.buf[total_pos + i] = static_cast<uint8_t>(total >> (56 - i * 8));
            return out.buf;
        };

        std::string err;
        // 4a. Uncompressed block with compressed_size != uncompressed_size fails cleanly.
        auto mismatch = make_raw_header_bundle({{64u, 32u, 0u}}, 64);
        expect(Bundle::open(std::make_shared<MemoryFile>(mismatch), &err) == nullptr &&
                   err == "uncompressed block size mismatch",
               "uncompressed block with compressed_size != uncompressed_size rejected (" + err + ")");

        // 4b. Compressed (LZ4) block with uncompressed_size > 64 MiB still fails with "block size out of range".
        err.clear();
        auto huge_lz4 = make_raw_header_bundle({{(64u << 20) + 1u, 16u, 2u}}, 32);
        expect(Bundle::open(std::make_shared<MemoryFile>(huge_lz4), &err) == nullptr &&
                   err == "block size out of range",
               "compressed LZ4 block > 64 MiB still rejected with 'block size out of range' (" + err + ")");

        // 4c. Block running past EOF (compressed_size > f.size() - file_off) fails cleanly.
        err.clear();
        auto past_eof = make_raw_header_bundle({{80u << 20, 80u << 20, 0u}}, 64);
        expect(Bundle::open(std::make_shared<MemoryFile>(past_eof), &err) == nullptr &&
                   err == "blocks run past end of file",
               "uncompressed block extending past EOF rejected (" + err + ")");

        // 4d. Multi-block cumulative file_off + compressed_size > f.size() fails cleanly.
        err.clear();
        auto multi_past_eof = make_raw_header_bundle({{32u, 32u, 0u}, {32u, 32u, 0u}}, 48);
        expect(Bundle::open(std::make_shared<MemoryFile>(multi_past_eof), &err) == nullptr &&
                   err == "blocks run past end of file",
               "cumulative blocks running past EOF rejected (" + err + ")");

        // 4e. kPaddingAtStart pushing data_at past EOF fails cleanly.
        err.clear();
        auto pad_past_eof = make_raw_header_bundle({{0u, 0u, 0u}}, 0, /*pad_start=*/true);
        // Only assert if info size was not already 16-byte aligned (info size = 16 + 4 + 10 + 4 = 34 bytes -> pad = 14).
        expect(Bundle::open(std::make_shared<MemoryFile>(pad_past_eof), &err) == nullptr &&
                   err == "blocks run past end of file",
               "kPaddingAtStart pushing data_at past EOF rejected (" + err + ")");
    }
}

void test_monobehaviour_embedded_typetree_remainder() {
    auto add_pptr_node = [](TypeTree& t, uint8_t level, const char* type_name, const char* field_name) {
        t.add_node(level, type_name, field_name, 12, 0, 1, 0);
        t.add_node(static_cast<uint8_t>(level + 1), "int", "m_FileID", 4, 0, 1, 0);
        t.add_node(static_cast<uint8_t>(level + 1), "SInt64", "m_PathID", 8, 0, 1, 0);
    };
    auto add_string_node = [](TypeTree& t, uint8_t level, const char* field_name) {
        t.add_node(level, "string", field_name, -1, 0, 1, 0);
        t.add_node(static_cast<uint8_t>(level + 1), "Array", "Array", -1, kAlignFlag, 1, 0);
        t.add_node(static_cast<uint8_t>(level + 2), "int", "size", 4, 0, 1, 0);
        t.add_node(static_cast<uint8_t>(level + 2), "char", "data", 1, 0, 1, 0);
    };
    auto add_mb_base_nodes = [&](TypeTree& t, bool with_name, bool with_editor_fields) {
        t.class_id = unity::MonoBehaviour::kClassId;
        t.add_node(0, "MonoBehaviour", "Base", -1, 0, 1, 0);
        if (with_editor_fields) {
            t.add_node(1, "unsigned int", "m_ObjectHideFlags", 4, 0, 1, 0);
        }
        add_pptr_node(t, 1, "PPtr<GameObject>", "m_GameObject");
        t.add_node(1, "UInt8", "m_Enabled", 1, kAlignFlag, 1, 0);
        if (with_editor_fields) {
            t.add_node(1, "unsigned int", "m_EditorHideFlags", 4, 0, 1, 0);
        }
        add_pptr_node(t, 1, "PPtr<MonoScript>", "m_Script");
        if (with_name) {
            add_string_node(t, 1, "m_Name");
        }
        if (with_editor_fields) {
            add_string_node(t, 1, "m_EditorClassIdentifier");
        }
    };

    // Script A: embedded per-script TypeTree with int + string + PPtr after m_Name.
    TypeTree t_script_a;
    add_mb_base_nodes(t_script_a, /*with_name=*/true, /*with_editor_fields=*/false);
    t_script_a.add_node(1, "int", "m_Health", 4, 0, 1, 0);
    add_string_node(t_script_a, 1, "m_Title");
    add_pptr_node(t_script_a, 1, "PPtr<Object>", "m_Target");
    expect(t_script_a.finish(), "mb remainder: t_script_a finishes");

    // Script B: embedded per-script TypeTree with a large byte vector (> 64 KiB streaming path).
    TypeTree t_script_b;
    add_mb_base_nodes(t_script_b, /*with_name=*/true, /*with_editor_fields=*/false);
    t_script_b.add_node(1, "vector", "m_Blob", -1, 0, 1, 0);
    t_script_b.add_node(2, "Array", "Array", -1, kAlignFlag, 1, 0);
    t_script_b.add_node(3, "int", "size", 4, 0, 1, 0);
    t_script_b.add_node(3, "UInt8", "data", 1, 0, 1, 0);
    t_script_b.add_node(1, "int", "m_Checksum", 4, 0, 1, 0);
    expect(t_script_b.finish(), "mb remainder: t_script_b finishes");

    // Base-only (stripped-style) TypeTree: only m_GameObject, m_Enabled, m_Script, m_Name.
    TypeTree t_base_only;
    add_mb_base_nodes(t_base_only, /*with_name=*/true, /*with_editor_fields=*/false);
    expect(t_base_only.finish(), "mb remainder: t_base_only finishes");

    // Editor-built embedded TypeTree: m_ObjectHideFlags, m_EditorHideFlags, m_EditorClassIdentifier + script fields.
    TypeTree t_editor;
    add_mb_base_nodes(t_editor, /*with_name=*/true, /*with_editor_fields=*/true);
    t_editor.add_node(1, "int", "m_Value", 4, 0, 1, 0);
    add_string_node(t_editor, 1, "m_Note");
    expect(t_editor.finish(), "mb remainder: t_editor finishes");

    // Synthetic TypeTree omitting m_Name (ending at m_Script) + trailing script int.
    TypeTree t_no_name;
    add_mb_base_nodes(t_no_name, /*with_name=*/false, /*with_editor_fields=*/false);
    t_no_name.add_node(1, "int", "m_AfterScript", 4, 0, 1, 0);
    expect(t_no_name.finish(), "mb remainder: t_no_name finishes");

    // Synthetic TypeTree where m_Enabled (aligned 1-byte UInt8) is the last matched field.
    TypeTree t_ends_at_enabled;
    t_ends_at_enabled.class_id = unity::MonoBehaviour::kClassId;
    t_ends_at_enabled.add_node(0, "MonoBehaviour", "Base", -1, 0, 1, 0);
    add_pptr_node(t_ends_at_enabled, 1, "PPtr<GameObject>", "m_GameObject");
    t_ends_at_enabled.add_node(1, "UInt8", "m_Enabled", 1, kAlignFlag, 1, 0);
    t_ends_at_enabled.add_node(1, "int", "m_AfterEnabled", 4, 0, 1, 0);
    expect(t_ends_at_enabled.finish(), "mb remainder: t_ends_at_enabled finishes");

    // Build a format-22 SerializedFile with all 6 MonoBehaviour types (each with its own type_index).
    struct TypeEntry {
        const TypeTree* tree;
        int16_t script_idx;
        uint8_t script_id_seed;
    };
    const std::vector<TypeEntry> type_entries = {
        {&t_script_a, 0, 0x10},
        {&t_script_b, 1, 0x20},
        {&t_base_only, 2, 0x30},
        {&t_editor, 3, 0x40},
        {&t_no_name, 4, 0x50},
        {&t_ends_at_enabled, 5, 0x60},
    };

    auto encode_mb_header = [](ByteWriter& w, int32_t go_fid, int64_t go_pid, bool enabled, int32_t sc_fid,
                               int64_t sc_pid, const std::string* name, const std::string* editor_id = nullptr) {
        if (editor_id) w.u32(0);  // m_ObjectHideFlags
        w.i32(go_fid);
        w.i64(go_pid);
        w.u8(enabled ? 1 : 0);
        w.align(4);
        if (editor_id) w.u32(0);  // m_EditorHideFlags
        w.i32(sc_fid);
        w.i64(sc_pid);
        if (name) w.aligned_string(*name);
        if (editor_id) w.aligned_string(*editor_id);
    };

    // Managed payload for Script A: int(42) + string("hello") + PPtr(2, 9999).
    ByteWriter managed_a(false);
    managed_a.i32(42);
    managed_a.aligned_string("hello");
    managed_a.i32(2);
    managed_a.i64(9999);

    // Managed payload for Script B (> 64 KiB streaming path): 80 KiB byte vector + int checksum.
    constexpr size_t kLargeBlobBytes = 80 * 1024 + 3;  // intentionally non-4-aligned length
    ByteWriter managed_b(false);
    managed_b.i32(static_cast<int32_t>(kLargeBlobBytes));
    for (size_t i = 0; i < kLargeBlobBytes; ++i) {
        managed_b.u8(static_cast<uint8_t>((i * 73u + 19u) & 0xFFu));
    }
    managed_b.align(4);
    managed_b.i32(0x12345678);

    // Managed payload for Editor-built object: int(777) + string("ed-note").
    ByteWriter managed_ed(false);
    managed_ed.i32(777);
    managed_ed.aligned_string("ed-note");

    // Managed payload for synthetic no-m_Name object: int(0x55AA1234).
    ByteWriter managed_no_name(false);
    managed_no_name.i32(0x55AA1234);

    auto make_obj_bytes = [&](int32_t go_fid, int64_t go_pid, bool enabled, int32_t sc_fid, int64_t sc_pid,
                              const std::string* name, const std::vector<uint8_t>& managed,
                              const std::string* editor_id = nullptr) {
        ByteWriter w(false);
        encode_mb_header(w, go_fid, go_pid, enabled, sc_fid, sc_pid, name, editor_id);
        if (!managed.empty()) w.raw(managed.data(), managed.size());
        return w.buf;
    };

    std::vector<SyntheticObj> objs;
    const std::string name_small = "SmallEmbedded";
    objs.push_back({101, 0, make_obj_bytes(0, 1001, true, 1, 5001, &name_small, managed_a.buf)});

    const std::string name_large = "LargeEmbedded";
    objs.push_back({102, 1, make_obj_bytes(0, 1002, false, 1, 5002, &name_large, managed_b.buf)});

    // Stripped-style (base 4-field TypeTree + trailing raw managed bytes): small and > 64 KiB large.
    const std::string name_stripped_small = "StrippedSmall";
    objs.push_back({103, 2, make_obj_bytes(0, 1003, true, 1, 5003, &name_stripped_small, managed_a.buf)});
    const std::string name_stripped_large = "StrippedLarge";
    objs.push_back({104, 2, make_obj_bytes(0, 1004, true, 1, 5004, &name_stripped_large, managed_b.buf)});

    // Empty managed-field payload (0 bytes after m_Name).
    const std::string name_empty_payload = "EmptyPayload";
    objs.push_back({105, 2, make_obj_bytes(0, 1005, true, 1, 5005, &name_empty_payload, {})});

    // Non-aligned m_Name lengths 0, 1, 2, 3, 4, 5 with embedded Script A TypeTree.
    const std::vector<std::string> align_names = {"", "a", "ab", "abc", "abcd", "abcde"};
    for (size_t i = 0; i < align_names.size(); ++i) {
        objs.push_back({static_cast<int64_t>(200 + i), 0,
                        make_obj_bytes(0, static_cast<int64_t>(2000 + i), (i % 2) == 0, 1, 5001,
                                       &align_names[i], managed_a.buf)});
    }

    // Editor-built MonoBehaviour with non-4-aligned m_EditorClassIdentifier after m_Name.
    const std::string name_ed = "EditorAsset";
    const std::string ed_id = "Asm::MyNs::MyType";  // length 17 (non-4-aligned)
    objs.push_back({301, 3, make_obj_bytes(0, 3001, true, 1, 5006, &name_ed, managed_ed.buf, &ed_id)});

    // Synthetic MonoBehaviour omitting m_Name.
    objs.push_back({302, 4, make_obj_bytes(0, 3002, true, 1, 5007, nullptr, managed_no_name.buf)});

    // Synthetic MonoBehaviour ending at m_Enabled (aligned 1-byte scalar) + trailing int.
    ByteWriter managed_after_enabled(false);
    managed_after_enabled.i32(0x13572468);
    {
        ByteWriter w(false);
        w.i32(0);
        w.i64(3003);
        w.u8(1);
        w.align(4);  // m_Enabled kAlignFlag (3 pad bytes)
        w.raw(managed_after_enabled.buf.data(), managed_after_enabled.buf.size());
        objs.push_back({303, 5, w.buf});
    }

    // Serialize format-22 file containing all types and objects.
    ByteWriter meta(false);
    meta.buf.resize(48, 0);
    meta.cstr("6000.0.60f1");
    meta.i32(19);
    meta.boolean(true);  // enable_type_tree
    meta.i32(static_cast<int32_t>(type_entries.size()));
    for (const TypeEntry& te : type_entries) {
        meta.i32(te.tree->class_id);
        meta.boolean(false);
        meta.i16(te.script_idx);
        uint8_t sid[16];
        for (int k = 0; k < 16; ++k) sid[k] = static_cast<uint8_t>(te.script_id_seed + k);
        meta.raw(sid, 16);
        meta.raw(te.tree->layout_hash(), 16);
        write_typetree_blob_v22(meta, *te.tree);
        meta.i32(0);  // dependencies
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
    meta.i32(static_cast<int32_t>(type_entries.size()));  // scripts
    for (size_t i = 0; i < type_entries.size(); ++i) {
        meta.i32(0);
        meta.align(4);
        meta.i64(static_cast<int64_t>(5001 + i));
    }
    meta.i32(0);  // externals
    meta.i32(0);  // ref types
    meta.cstr("mb-remainder-test");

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
    hdr.u32(0); hdr.u32(0); hdr.u32(22); hdr.u32(0);
    hdr.u8(0); hdr.u8(0); hdr.u8(0); hdr.u8(0);
    hdr.u32(metadata_size);
    hdr.u64(total_size);
    hdr.u64(data_offset);
    hdr.u64(0);
    std::memcpy(meta.buf.data(), hdr.buf.data(), 48);

    // Pack into a real UnityFS LZ4 AssetBundle and mount in AssetDatabase.
    const std::vector<uint8_t> bundle_bytes = build_unityfs_lz4_bundle(
        {{"CAB-mb-bundle", 4, meta.buf}}, 16 * 1024, /*info_at_end=*/true, /*pad_data_start=*/true);
    std::string err;
    auto bundle = Bundle::open(std::make_shared<MemoryFile>(bundle_bytes), &err);
    expect(bundle != nullptr, "mb remainder: UnityFS bundle opens cleanly (" + err + ")");
    if (!bundle) return;

    struct NullFS final : IFileSystem {
        std::unique_ptr<IFile> open(const std::string&) override { return nullptr; }
    } nfs;
    AssetDatabase db(nfs, "", "");
    expect(db.mount_bundle(bundle), "mb remainder: AssetDatabase::mount_bundle succeeds");
    SerializedFile* sf = db.file("CAB-mb-bundle");
    expect(sf != nullptr, "mb remainder: AssetDatabase::file opens CAB-mb-bundle");
    if (!sf) return;

    // 1. Small embedded-TypeTree MonoBehaviour (<= 64 KiB scratch path) via load() and get().
    {
        ObjectHandle h = db.find(sf, 101);
        unity::MonoBehaviour mb;
        expect(db.load(h, mb), "mb remainder: small embedded load() succeeds");
        expect_eq(mb.game_object.file_id, 0, "mb remainder: small embedded m_GameObject.file_id");
        expect_eq(mb.game_object.path_id, int64_t(1001), "mb remainder: small embedded m_GameObject.path_id");
        expect(mb.enabled, "mb remainder: small embedded m_Enabled");
        expect_eq(mb.script.file_id, 1, "mb remainder: small embedded m_Script.file_id");
        expect_eq(mb.script.path_id, int64_t(5001), "mb remainder: small embedded m_Script.path_id");
        expect_eq(mb.name, name_small, "mb remainder: small embedded m_Name");
        expect(mb.raw == managed_a.buf, "mb remainder: small embedded raw matches exact managed payload");

        const unity::MonoBehaviour* cached = db.get<unity::MonoBehaviour>(h);
        expect(cached != nullptr && cached->name == name_small && cached->raw == managed_a.buf,
               "mb remainder: small embedded get<MonoBehaviour>() returns exact raw payload");

        unity::MonoBehaviour mb_no_rem;
        expect(db.load(h, mb_no_rem, /*with_remainder=*/false),
               "mb remainder: small embedded load(..., with_remainder=false) succeeds");
        expect_eq(mb_no_rem.name, name_small, "mb remainder: with_remainder=false populates m_Name");
        expect(mb_no_rem.raw.empty(), "mb remainder: with_remainder=false leaves raw empty (small)");
    }

    // 2. Large embedded-TypeTree MonoBehaviour (> 64 KiB streaming path).
    {
        ObjectHandle h = db.find(sf, 102);
        expect(h && h.size() > 64 * 1024, "mb remainder: large embedded object exceeds 64 KiB streaming threshold");
        unity::MonoBehaviour mb;
        expect(db.load(h, mb), "mb remainder: large embedded load() succeeds");
        expect_eq(mb.game_object.path_id, int64_t(1002), "mb remainder: large embedded m_GameObject.path_id");
        expect(!mb.enabled, "mb remainder: large embedded m_Enabled == false");
        expect_eq(mb.script.path_id, int64_t(5002), "mb remainder: large embedded m_Script.path_id");
        expect_eq(mb.name, name_large, "mb remainder: large embedded m_Name");
        expect_eq(mb.raw.size(), managed_b.buf.size(), "mb remainder: large embedded raw size");
        expect(mb.raw == managed_b.buf, "mb remainder: large embedded raw matches exact >64 KiB managed payload");

        unity::MonoBehaviour mb_no_rem;
        expect(db.load(h, mb_no_rem, /*with_remainder=*/false),
               "mb remainder: large embedded load(..., with_remainder=false) succeeds");
        expect_eq(mb_no_rem.name, name_large, "mb remainder: large with_remainder=false populates m_Name");
        expect(mb_no_rem.raw.empty(), "mb remainder: with_remainder=false leaves raw empty (large)");
    }

    // 3. Distinct MonoBehaviour script types do not alias in SerializedFile::layout() or AssetDatabase::program().
    {
        const ObjectInfo* oa = sf->find(101);
        const ObjectInfo* ob = sf->find(102);
        expect(oa && ob && sf->layout(*oa).tree != sf->layout(*ob).tree,
               "mb remainder: distinct scripts in same bundle have distinct TypeTree pointers");
        const Program* pa = db.program(sf, *oa, unity::MonoBehaviour::kFields);
        const Program* pb = db.program(sf, *ob, unity::MonoBehaviour::kFields);
        expect(pa != nullptr && pb != nullptr && pa != pb,
               "mb remainder: distinct scripts compile to distinct cached Programs");
    }

    // 4. Stripped-style (base 4-field TypeTree + trailing raw bytes) for both small and large objects.
    {
        unity::MonoBehaviour mb_small;
        expect(db.load(db.find(sf, 103), mb_small), "mb remainder: stripped small load() succeeds");
        expect_eq(mb_small.name, name_stripped_small, "mb remainder: stripped small m_Name");
        expect(mb_small.raw == managed_a.buf, "mb remainder: stripped small raw matches exact managed payload");

        ObjectHandle h_large = db.find(sf, 104);
        expect(h_large && h_large.size() > 64 * 1024, "mb remainder: stripped large exceeds 64 KiB");
        unity::MonoBehaviour mb_large;
        expect(db.load(h_large, mb_large), "mb remainder: stripped large load() succeeds");
        expect_eq(mb_large.name, name_stripped_large, "mb remainder: stripped large m_Name");
        expect(mb_large.raw == managed_b.buf, "mb remainder: stripped large raw matches exact >64 KiB payload");
    }

    // 5. Empty managed-field payload (0 bytes after m_Name).
    {
        unity::MonoBehaviour mb;
        expect(db.load(db.find(sf, 105), mb), "mb remainder: empty managed payload load() succeeds");
        expect_eq(mb.name, name_empty_payload, "mb remainder: empty payload m_Name");
        expect(mb.raw.empty(), "mb remainder: empty payload yields 0-byte raw");
    }

    // 6. Non-aligned m_Name string lengths 0..5 consume exact 4-byte padding before raw begins.
    for (size_t i = 0; i < align_names.size(); ++i) {
        unity::MonoBehaviour mb;
        const std::string tag = "mb remainder: m_Name len " + std::to_string(i);
        expect(db.load(db.find(sf, static_cast<int64_t>(200 + i)), mb), tag + " load() succeeds");
        expect_eq(mb.name, align_names[i], (tag + " m_Name").c_str());
        expect(mb.enabled == ((i % 2) == 0), tag + " m_Enabled");
        expect(mb.raw == managed_a.buf, tag + " raw starts at exact 4-byte-aligned managed payload");
    }

    // 7. Editor-built MonoBehaviour with m_EditorClassIdentifier after m_Name.
    {
        unity::MonoBehaviour mb;
        expect(db.load(db.find(sf, 301), mb), "mb remainder: editor-built load() succeeds");
        expect_eq(mb.name, name_ed, "mb remainder: editor-built m_Name");
        expect_eq(mb.editor_class_identifier, ed_id, "mb remainder: editor-built m_EditorClassIdentifier");
        expect(mb.raw == managed_ed.buf,
               "mb remainder: editor-built raw begins right after aligned m_EditorClassIdentifier");
    }

    // 8. Synthetic MonoBehaviour TypeTree omitting m_Name (ending at m_Script) and ending at m_Enabled.
    {
        unity::MonoBehaviour mb;
        expect(db.load(db.find(sf, 302), mb), "mb remainder: no-m_Name load() succeeds");
        expect_eq(mb.game_object.path_id, int64_t(3002), "mb remainder: no-m_Name m_GameObject.path_id");
        expect_eq(mb.script.path_id, int64_t(5007), "mb remainder: no-m_Name m_Script.path_id");
        expect(mb.name.empty(), "mb remainder: no-m_Name keeps empty name");
        expect(mb.raw == managed_no_name.buf, "mb remainder: no-m_Name raw matches trailing script field");

        unity::MonoBehaviour mb_enabled;
        expect(db.load(db.find(sf, 303), mb_enabled), "mb remainder: m_Enabled-last load() succeeds");
        expect_eq(mb_enabled.game_object.path_id, int64_t(3003), "mb remainder: m_Enabled-last m_GameObject.path_id");
        expect(mb_enabled.enabled, "mb remainder: m_Enabled-last m_Enabled");
        expect(mb_enabled.raw == managed_after_enabled.buf,
               "mb remainder: m_Enabled-last consumes 4-byte alignment and preserves exact remainder");
    }

    // 9. Program::run_bound_fields() vs run_fields() when the last matched top-level child is an aligned
    //    struct with a trailing unbound subfield followed by trailing unbound root fields.
    {
        TypeTree t;
        t.class_id = 1099;
        t.add_node(0, "HeaderWithTail", "Base", -1, 0, 1, 0);
        t.add_node(1, "SubHeader", "m_Header", -1, kAlignFlag, 1, 0);
        t.add_node(2, "UInt8", "version", 1, 0, 1, 0);
        t.add_node(2, "UInt8", "reserved", 1, 0, 1, 0);
        t.add_node(1, "int", "m_Payload", 4, 0, 1, 0);
        expect(t.finish(), "mb remainder: HeaderWithTail tree finishes");

        struct SubOut { uint8_t version = 0; };
        struct RootOut { SubOut header; };
        static const Field kSubFields[] = {RADICAL_SER_FIELD(SubOut, "version", U8, version)};
        static const FieldTable kSubTable = {"SubHeader", kSubFields, 1};
        static const Field kRootFields[] = {RADICAL_SER_STRUCT(RootOut, "m_Header", header, &kSubTable)};
        static const FieldTable kRootTable = {"HeaderWithTail", kRootFields, 1};

        ByteWriter w(false);
        w.u8(7);     // version
        w.u8(0xAA);  // reserved
        w.align(4);  // m_Header kAlignFlag (2 pad bytes)
        w.i32(0xCAFEBABE);

        auto prog = Program::compile(t, kRootTable, nullptr);
        expect(prog != nullptr, "mb remainder: HeaderWithTail Program::compile succeeds");
        if (prog) {
            RootOut o_fields;
            ByteReader r_fields(w.buf.data(), w.buf.size(), false);
            expect(prog->run_fields(r_fields, &o_fields, 0) && o_fields.header.version == 7 &&
                       r_fields.pos() == 1,
                   "run_fields() stops right after last populated scalar");

            RootOut o_bound;
            ByteReader r_bound(w.buf.data(), w.buf.size(), false);
            expect(prog->run_bound_fields(r_bound, &o_bound, 0) && o_bound.header.version == 7 &&
                       r_bound.pos() == 4 && r_bound.remaining() == 4,
                   "run_bound_fields() finishes bound struct + alignment and leaves trailing unbound root field");
            expect_eq(r_bound.i32(), static_cast<int32_t>(0xCAFEBABE),
                      "run_bound_fields() remainder begins at exact trailing root field");
        }
    }

    // 10. Unaligned SubHeader (meta_flag = 0) with trailing unbound fixed-size subfield + fixed-size
    //     trailing unbound root field: emit_skip() must not coalesce across bound_root_ops_ (both
    //     FieldKind::Struct and dotted-path `inside` cases).
    {
        TypeTree t;
        t.class_id = 1098;
        t.add_node(0, "UnalignedHeaderWithTail", "Base", -1, 0, 1, 0);
        t.add_node(1, "SubHeader", "m_Header", 8, 0, 1, 0);
        t.add_node(2, "int", "version", 4, 0, 1, 0);
        t.add_node(2, "int", "reserved", 4, 0, 1, 0);
        t.add_node(1, "int", "m_Payload", 4, 0, 1, 0);
        expect(t.finish(), "mb remainder: UnalignedHeaderWithTail tree finishes");

        ByteWriter w(false);
        w.i32(42);          // m_Header.version
        w.i32(0x11223344);  // m_Header.reserved (unbound subfield)
        w.i32(0xCAFEBABE);  // m_Payload (unbound root field)

        // 10a. Bound via FieldKind::Struct.
        struct SubOut { int32_t version = 0; };
        struct StructRootOut { SubOut header; };
        static const Field kSubFields[] = {RADICAL_SER_FIELD(SubOut, "version", I32, version)};
        static const FieldTable kSubTable = {"UnalignedSub", kSubFields, 1};
        static const Field kStructRootFields[] = {RADICAL_SER_STRUCT(StructRootOut, "m_Header", header, &kSubTable)};
        static const FieldTable kStructRootTable = {"UnalignedStructRoot", kStructRootFields, 1};

        auto prog_struct = Program::compile(t, kStructRootTable, nullptr);
        expect(prog_struct != nullptr, "mb remainder: unaligned Struct Program::compile succeeds");
        if (prog_struct) {
            StructRootOut o_bound;
            ByteReader r_bound(w.buf.data(), w.buf.size(), false);
            expect(prog_struct->run_bound_fields(r_bound, &o_bound, 0) && o_bound.header.version == 42 &&
                       r_bound.pos() == 8 && r_bound.remaining() == 4,
                   "unaligned Struct run_bound_fields() does not coalesce trailing unbound root SkipFixed");
            expect_eq(r_bound.i32(), static_cast<int32_t>(0xCAFEBABE),
                      "unaligned Struct run_bound_fields() leaves all 4 bytes of m_Payload in remainder");

            StructRootOut o_full;
            ByteReader r_full(w.buf.data(), w.buf.size(), false);
            expect(prog_struct->run(r_full, &o_full, 0) && o_full.header.version == 42 && r_full.remaining() == 0,
                   "unaligned Struct run() still consumes full object");
        }

        // 10b. Bound via dotted path (`inside` branch in compile_children).
        struct DottedRootOut { int32_t version = 0; };
        static const Field kDottedFields[] = {RADICAL_SER_FIELD(DottedRootOut, "m_Header.version", I32, version)};
        static const FieldTable kDottedTable = {"UnalignedDottedRoot", kDottedFields, 1};

        auto prog_dotted = Program::compile(t, kDottedTable, nullptr);
        expect(prog_dotted != nullptr, "mb remainder: unaligned dotted-path Program::compile succeeds");
        if (prog_dotted) {
            DottedRootOut o_bound;
            ByteReader r_bound(w.buf.data(), w.buf.size(), false);
            expect(prog_dotted->run_bound_fields(r_bound, &o_bound, 0) && o_bound.version == 42 &&
                       r_bound.pos() == 8 && r_bound.remaining() == 4,
                   "unaligned dotted-path run_bound_fields() does not coalesce trailing unbound root SkipFixed");
            expect_eq(r_bound.i32(), static_cast<int32_t>(0xCAFEBABE),
                      "unaligned dotted-path run_bound_fields() leaves all 4 bytes of m_Payload in remainder");

            DottedRootOut o_full;
            ByteReader r_full(w.buf.data(), w.buf.size(), false);
            expect(prog_dotted->run(r_full, &o_full, 0) && o_full.version == 42 && r_full.remaining() == 0,
                   "unaligned dotted-path run() still consumes full object");
        }
    }

    // 11. Root-node kAlignFlag + unaligned last bound field (UInt8): stripped and embedded trees must
    //     produce identical remainders in run_bound_fields(), while run() still honors root alignment at EOF.
    {
        TypeTree t_stripped;
        t_stripped.class_id = 1097;
        t_stripped.add_node(0, "AlignedRoot", "Base", -1, kAlignFlag, 1, 0);
        t_stripped.add_node(1, "UInt8", "m_Tag", 1, 0, 1, 0);
        expect(t_stripped.finish(), "mb remainder: AlignedRoot stripped tree finishes");

        TypeTree t_embedded;
        t_embedded.class_id = 1097;
        t_embedded.add_node(0, "AlignedRoot", "Base", -1, kAlignFlag, 1, 0);
        t_embedded.add_node(1, "UInt8", "m_Tag", 1, 0, 1, 0);
        t_embedded.add_node(1, "UInt8", "m_Extra0", 1, 0, 1, 0);
        t_embedded.add_node(1, "UInt8", "m_Extra1", 1, 0, 1, 0);
        t_embedded.add_node(1, "UInt8", "m_Extra2", 1, 0, 1, 0);
        t_embedded.add_node(1, "int", "m_ExtraInt", 4, 0, 1, 0);
        expect(t_embedded.finish(), "mb remainder: AlignedRoot embedded tree finishes");

        struct TagOut { uint8_t tag = 0; };
        static const Field kTagFields[] = {RADICAL_SER_FIELD(TagOut, "m_Tag", U8, tag)};
        static const FieldTable kTagTable = {"AlignedRoot", kTagFields, 1};

        ByteWriter w(false);
        w.u8(0x5A);  // m_Tag
        w.u8(0x11);  // m_Extra0
        w.u8(0x22);  // m_Extra1
        w.u8(0x33);  // m_Extra2
        w.i32(0x44556677);

        auto p_stripped = Program::compile(t_stripped, kTagTable, nullptr);
        auto p_embedded = Program::compile(t_embedded, kTagTable, nullptr);
        expect(p_stripped != nullptr && p_embedded != nullptr, "mb remainder: AlignedRoot programs compile");
        if (p_stripped && p_embedded) {
            TagOut os, oe;
            ByteReader rs(w.buf.data(), w.buf.size(), false);
            ByteReader re(w.buf.data(), w.buf.size(), false);
            expect(p_stripped->run_bound_fields(rs, &os, 0) && os.tag == 0x5A && rs.pos() == 1,
                   "root kAlignFlag stripped run_bound_fields() does not mutate/align last bound op");
            expect(p_embedded->run_bound_fields(re, &oe, 0) && oe.tag == 0x5A && re.pos() == 1,
                   "root kAlignFlag embedded run_bound_fields() stops at same byte offset");
            std::vector<uint8_t> rem_s(rs.cursor(), rs.cursor() + rs.remaining());
            std::vector<uint8_t> rem_e(re.cursor(), re.cursor() + re.remaining());
            expect(rem_s == rem_e && rem_s.size() == 7 && rem_s[0] == 0x11 && rem_s[1] == 0x22 && rem_s[2] == 0x33,
                   "root kAlignFlag stripped and embedded trees yield identical remainder");

            // run_fields() also skips the trailing Align op on the stripped tree.
            TagOut of;
            ByteReader rf(w.buf.data(), w.buf.size(), false);
            expect(p_stripped->run_fields(rf, &of, 0) && of.tag == 0x5A && rf.pos() == 1,
                   "root kAlignFlag stripped run_fields() trims trailing Align op");

            // run() on the stripped tree still executes root kAlignFlag to 4-byte boundary.
            const uint8_t padded_obj[4] = {0x5A, 0x00, 0x00, 0x00};
            TagOut orun;
            ByteReader rrun(padded_obj, sizeof(padded_obj), false);
            expect(p_stripped->run(rrun, &orun, 0) && orun.tag == 0x5A && rrun.pos() == 4 && rrun.remaining() == 0,
                   "root kAlignFlag stripped run() still executes root alignment at EOF");
        }
    }

    // 12. Format < 16 (format = 15) SerializedFile with two negative class_id MonoBehaviour types
    //     (-1, -2) having distinct embedded TypeTrees: verify non-aliasing in layout_for_type() and
    //     accurate remainder on both.
    {
        auto write_typetree_blob_v15 = [](ByteWriter& w, const TypeTree& tree) {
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
            }
            w.raw(tree.strings.data(), tree.strings.size());
        };

        // Type -1: standard MonoBehaviour base (with m_Name) + int m_Score.
        TypeTree t_neg1;
        add_mb_base_nodes(t_neg1, /*with_name=*/true, /*with_editor_fields=*/false);
        t_neg1.class_id = -1;
        t_neg1.add_node(1, "int", "m_Score", 4, 0, 1, 0);
        expect(t_neg1.finish(), "mb remainder v15: t_neg1 finishes");

        // Type -2: editor-style MonoBehaviour base (extra leading/trailing fields) + string m_Tag + int m_Rank.
        // Distinct layout guarantees aliasing with -1 would corrupt both header and remainder.
        TypeTree t_neg2;
        add_mb_base_nodes(t_neg2, /*with_name=*/true, /*with_editor_fields=*/true);
        t_neg2.class_id = -2;
        add_string_node(t_neg2, 1, "m_Tag");
        t_neg2.add_node(1, "int", "m_Rank", 4, 0, 1, 0);
        expect(t_neg2.finish(), "mb remainder v15: t_neg2 finishes");

        ByteWriter rem_neg1(false);
        rem_neg1.i32(9001);
        ByteWriter rem_neg2(false);
        rem_neg2.aligned_string("v15-tag");
        rem_neg2.i32(77);

        const std::string n1 = "V15ScriptOne";
        const std::string n2 = "V15ScriptTwo";
        const std::string ed2 = "V15Asm::TypeTwo";
        const std::vector<uint8_t> p1 = make_obj_bytes(0, 8101, true, 0, 9101, &n1, rem_neg1.buf);
        const std::vector<uint8_t> p2 = make_obj_bytes(0, 8102, false, 0, 9102, &n2, rem_neg2.buf, &ed2);

        // Assemble format-15 SerializedFile (20-byte BE header + LE metadata + data).
        ByteWriter f15(false);
        f15.buf.resize(20, 0);
        f15.cstr("5.4.0f3");  // unity_version
        f15.i32(19);          // platform
        f15.boolean(true);    // enable_type_tree

        // Types table: class_id -1 and -2 (each has 16-byte script_id + 16-byte old_type_hash + v15 TypeTree).
        f15.i32(2);
        const TypeTree* v15_trees[2] = {&t_neg1, &t_neg2};
        for (int ti = 0; ti < 2; ++ti) {
            f15.i32(v15_trees[ti]->class_id);  // -1, -2
            uint8_t sid[16];
            for (int k = 0; k < 16; ++k) sid[k] = static_cast<uint8_t>(0xA0 + ti * 16 + k);
            f15.raw(sid, 16);
            f15.raw(v15_trees[ti]->layout_hash(), 16);
            write_typetree_blob_v15(f15, *v15_trees[ti]);
        }

        // Object table (format 15: align4, i64 path_id, u32 start, u32 size, i32 type_id, u16 class_id, i16 script_idx, u8 stripped).
        const uint32_t off1 = 0;
        const uint32_t off2 = static_cast<uint32_t>((p1.size() + 7u) & ~size_t(7));
        f15.i32(2);
        // Object 1 (type_id = -1, class_id = 114, script_type_index = 0)
        f15.align(4);
        f15.i64(401);
        f15.u32(off1);
        f15.u32(static_cast<uint32_t>(p1.size()));
        f15.i32(-1);
        f15.u16(static_cast<uint16_t>(unity::MonoBehaviour::kClassId));
        f15.i16(0);
        f15.u8(0);
        // Object 2 (type_id = -2, class_id = 114, script_type_index = 1)
        f15.align(4);
        f15.i64(402);
        f15.u32(off2);
        f15.u32(static_cast<uint32_t>(p2.size()));
        f15.i32(-2);
        f15.u16(static_cast<uint16_t>(unity::MonoBehaviour::kClassId));
        f15.i16(1);
        f15.u8(0);

        // Scripts table (2 scripts).
        f15.i32(2);
        f15.i32(0); f15.align(4); f15.i64(9101);
        f15.i32(0); f15.align(4); f15.i64(9102);
        // Externals (0) + user_info.
        f15.i32(0);
        f15.cstr("synthetic-v15");

        const uint32_t meta15_size = static_cast<uint32_t>(f15.buf.size() - 20);
        f15.align(16);
        const uint32_t data15_off = static_cast<uint32_t>(f15.buf.size());
        f15.raw(p1.data(), p1.size());
        if (f15.buf.size() < data15_off + off2) f15.buf.resize(data15_off + off2, 0);
        f15.raw(p2.data(), p2.size());

        ByteWriter hdr15(true);
        hdr15.u32(meta15_size);
        hdr15.u32(static_cast<uint32_t>(f15.buf.size()));
        hdr15.u32(15);
        hdr15.u32(data15_off);
        hdr15.u8(0); hdr15.u8(0); hdr15.u8(0); hdr15.u8(0);
        std::memcpy(f15.buf.data(), hdr15.buf.data(), 20);

        // Mount into an AssetDatabase via a UnityFS bundle to exercise SerializedFile + AssetDatabase end-to-end.
        const std::vector<uint8_t> b15_bytes = build_unityfs_lz4_bundle(
            {{"CAB-v15-mb", 4, f15.buf}}, 16 * 1024, /*info_at_end=*/false, /*pad_data_start=*/false);
        std::string err15;
        auto b15 = Bundle::open(std::make_shared<MemoryFile>(b15_bytes), &err15);
        expect(b15 != nullptr, "mb remainder v15: bundle opens (" + err15 + ")");
        if (b15) {
            expect(db.mount_bundle(b15), "mb remainder v15: mount_bundle succeeds");
            SerializedFile* sf15 = db.file("CAB-v15-mb");
            expect(sf15 != nullptr && sf15->format() == 15u, "mb remainder v15: opens format-15 SerializedFile");
            if (sf15) {
                const ObjectInfo* o1 = sf15->find(401);
                const ObjectInfo* o2 = sf15->find(402);
                expect(o1 && o2, "mb remainder v15: finds both negative-class_id MonoBehaviours");
                if (o1 && o2) {
                    expect_eq(sf15->object_type_index(*o1), 0, "mb remainder v15: o1 type_index == 0");
                    expect_eq(sf15->object_type_index(*o2), 1, "mb remainder v15: o2 type_index == 1");
                    expect_eq(sf15->object_class_id(*o1), unity::MonoBehaviour::kClassId, "mb remainder v15: o1 class_id == 114");
                    expect_eq(sf15->object_class_id(*o2), unity::MonoBehaviour::kClassId, "mb remainder v15: o2 class_id == 114");

                    const TypeLayout& l1 = sf15->layout(*o1);
                    const TypeLayout& l2 = sf15->layout(*o2);
                    expect(l1.source == TypeLayout::Source::Embedded && l2.source == TypeLayout::Source::Embedded,
                           "mb remainder v15: both use embedded TypeTrees");
                    expect(l1.tree != nullptr && l2.tree != nullptr && l1.tree != l2.tree,
                           "mb remainder v15: layout_for_type() does not alias negative class_id types");

                    unity::MonoBehaviour mb1, mb2;
                    expect(db.load(db.find(sf15, 401), mb1), "mb remainder v15: load(401) succeeds");
                    expect_eq(mb1.name, n1, "mb remainder v15: mb1 m_Name");
                    expect(mb1.enabled, "mb remainder v15: mb1 m_Enabled");
                    expect(mb1.raw == rem_neg1.buf, "mb remainder v15: mb1 exact remainder");

                    expect(db.load(db.find(sf15, 402), mb2), "mb remainder v15: load(402) succeeds");
                    expect_eq(mb2.name, n2, "mb remainder v15: mb2 m_Name");
                    expect(!mb2.enabled, "mb remainder v15: mb2 m_Enabled == false");
                    expect_eq(mb2.editor_class_identifier, ed2, "mb remainder v15: mb2 m_EditorClassIdentifier");
                    expect(mb2.raw == rem_neg2.buf, "mb remainder v15: mb2 exact remainder");
                }
            }
        }
    }
}

void test_embedded_typetree_dedup() {
    // Minimal in-memory IFileSystem for synthetic schema / AssetDatabase tests.
    class DedupMemFS final : public IFileSystem {
    public:
        void put(const std::string& path, std::vector<uint8_t> data) { files_[to_lower(path)] = std::move(data); }
        std::unique_ptr<IFile> open(const std::string& path) override {
            std::string key = to_lower(path);
            for (char& c : key)
                if (c == '\\') c = '/';
            auto it = files_.find(key);
            if (it == files_.end()) return nullptr;
            return std::make_unique<MemoryFile>(it->second);
        }

    private:
        std::unordered_map<std::string, std::vector<uint8_t>> files_;
    };

    // Writes a format-22 (32-byte node) or format-15 (24-byte node) TypeTree blob in either endianness.
    auto write_tree_blob = [](ByteWriter& w, const TypeTree& tree, uint32_t fmt) {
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
            if (fmt >= 19) w.u64(0);
        }
        w.raw(tree.strings.data(), tree.strings.size());
    };

    // Builds a format-22 SerializedFile supporting configurable endianness, custom raw type blobs,
    // and embedded ref_types.
    struct RawTypeEntry {
        int32_t class_id = 0;
        std::vector<uint8_t> blob;
        std::string class_name;
        std::string name_space;
        std::string assembly_name;
    };
    auto build_v22_custom = [](bool big_endian, const std::string& unity_ver, const std::vector<RawTypeEntry>& types,
                               const std::vector<RawTypeEntry>& ref_types, const std::vector<SyntheticObj>& objs) {
        ByteWriter meta(big_endian);
        meta.buf.resize(48, 0);
        meta.cstr(unity_ver);
        meta.i32(19);
        meta.boolean(true);  // enable_type_tree

        meta.i32(static_cast<int32_t>(types.size()));
        for (const auto& te : types) {
            meta.i32(te.class_id);
            meta.boolean(false);  // stripped
            meta.i16(-1);         // script_type_index
            if (te.class_id == 114) {
                uint8_t sid[16] = {};
                meta.raw(sid, 16);
            }
            uint8_t hash[16] = {};
            meta.raw(hash, 16);
            meta.raw(te.blob.data(), te.blob.size());
            meta.i32(0);  // dependencies count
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
        meta.i32(0);  // externals

        meta.i32(static_cast<int32_t>(ref_types.size()));
        for (const auto& rt : ref_types) {
            meta.i32(rt.class_id);
            meta.boolean(false);
            meta.i16(-1);
            uint8_t hash[16] = {};
            meta.raw(hash, 16);
            meta.raw(rt.blob.data(), rt.blob.size());
            meta.cstr(rt.class_name);
            meta.cstr(rt.name_space);
            meta.cstr(rt.assembly_name);
        }

        meta.cstr("dedup-test");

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
        hdr.u8(big_endian ? 1 : 0);
        hdr.u8(0);
        hdr.u8(0);
        hdr.u8(0);
        hdr.u32(metadata_size);
        hdr.u64(total_size);
        hdr.u64(data_offset);
        hdr.u64(0);
        std::memcpy(meta.buf.data(), hdr.buf.data(), 48);
        return meta.buf;
    };

    auto build_rtts_common_schema = [](const std::string& version,
                                       const std::vector<std::pair<uint32_t, std::string>>& common) {
        ByteWriter w(false);
        auto write_str = [&](const std::string& s) {
            w.u32(static_cast<uint32_t>(s.size()));
            w.raw(s.data(), s.size());
        };
        w.raw("RTTS", 4);
        w.u32(1);
        write_str(version);
        write_str("dedup-test");
        w.u32(static_cast<uint32_t>(common.size()));
        for (const auto& kv : common) write_str(kv.second);
        w.u32(static_cast<uint32_t>(common.size()));
        for (uint32_t i = 0; i < common.size(); ++i) {
            w.u32(common[i].first);
            w.u32(i);
        }
        w.u32(0);  // 0 classes
        return w.buf;
    };

    auto make_ref_tree = []() {
        TypeTree t;
        t.class_id = -2;
        t.add_node(0, "RefPayload", "Base", -1, 0, 1, 0);
        t.add_node(1, "int", "m_Value", 4, 0, 1, 0);
        expect(t.finish(), "make_ref_tree finish()", false);
        return t;
    };

    // 0. Direct TypeTree::matches_blob checks: endianness, common-string fallbacks, out-of-range offsets, malformed blobs.
    {
        // Build a blob that exercises: local string, common string (off 4), missing common string (off 77),
        // and out-of-range local string offset (999).
        std::unordered_map<uint32_t, std::string> common_a = {{4, "m_CommonField"}};
        std::unordered_map<uint32_t, std::string> common_b = {{4, "m_OtherField"}};

        for (bool be : {false, true}) {
            for (uint32_t fmt : {15u, 22u}) {
                ByteWriter bw(be);
                const std::string local_strings = std::string("Root\0Base\0int\0", 14);
                bw.i32(4);  // node_count
                bw.i32(static_cast<int32_t>(local_strings.size()));
                auto emit_node = [&](int16_t ver, uint8_t lvl, uint8_t tf, uint32_t type_off, uint32_t name_off,
                                     int32_t bsz, int32_t idx, uint32_t meta_flag) {
                    bw.i16(ver);
                    bw.u8(lvl);
                    bw.u8(tf);
                    bw.u32(type_off);
                    bw.u32(name_off);
                    bw.i32(bsz);
                    bw.i32(idx);
                    bw.u32(meta_flag);
                    if (fmt >= 19) bw.u64(0);
                };
                emit_node(1, 0, 0, 0, 5, -1, 0, 0);                  // Root Base
                emit_node(1, 1, 0, 10, 0x80000004u, 4, 1, 0);        // int <common 4>
                emit_node(2, 1, 1, 10, 0x80000000u | 77u, 4, 2, 0);  // int ?77 (missing common)
                emit_node(1, 1, 0, 10, 999u, 4, 3, kAlignFlag);      // int ? (out-of-range local)
                bw.raw(local_strings.data(), local_strings.size());

                TypeTree parsed;
                ByteReader br(bw.buf.data(), bw.buf.size(), be);
                expect(TypeTree::parse_blob(br, fmt, &common_a, parsed), "matches_blob setup parse_blob succeeds");
                parsed.class_id = 3001;

                expect(parsed.matches_blob(bw.buf.data(), bw.buf.size(), fmt, be, &common_a, 3001),
                       "matches_blob succeeds on exact blob");
                expect(!parsed.matches_blob(bw.buf.data(), bw.buf.size(), fmt, be, &common_a, 3002),
                       "matches_blob rejects mismatched class_id");
                expect(!parsed.matches_blob(bw.buf.data(), bw.buf.size(), fmt, be, &common_b, 3001),
                       "matches_blob rejects different common_strings resolution");
                expect(!parsed.matches_blob(bw.buf.data(), bw.buf.size(), fmt, be, nullptr, 3001),
                       "matches_blob rejects null common when common string was resolved");
                expect(!parsed.matches_blob(bw.buf.data(), bw.buf.size(), fmt, !be, &common_a, 3001),
                       "matches_blob rejects wrong endianness");
                expect(!parsed.matches_blob(bw.buf.data(), bw.buf.size() - 1, fmt, be, &common_a, 3001),
                       "matches_blob rejects truncated blob");
                expect(!parsed.matches_blob(nullptr, 0, fmt, be, &common_a, 3001), "matches_blob rejects null blob");
            }
        }

        // Malformed header rejection in matches_blob.
        TypeTree sample = make_sample_tree(false);
        ByteWriter bad_zero(false);
        bad_zero.i32(0);
        bad_zero.i32(0);
        expect(!sample.matches_blob(bad_zero.buf.data(), bad_zero.buf.size(), 22, false, nullptr, sample.class_id),
               "matches_blob rejects node_count == 0");
        ByteWriter bad_neg_str(false);
        bad_neg_str.i32(1);
        bad_neg_str.i32(-4);
        expect(!sample.matches_blob(bad_neg_str.buf.data(), bad_neg_str.buf.size(), 22, false, nullptr,
                                    sample.class_id),
               "matches_blob rejects negative string_size");
    }

    // 1. Two SerializedFiles with identical embedded TypeTrees (both types_ and ref_types_) share exact pointers.
    TypeTree::prune_intern_cache();
    {
        TypeTree t0 = make_sample_tree(false);
        TypeTree rt0 = make_ref_tree();
        ByteWriter bw0(false), bw_ref(false);
        write_tree_blob(bw0, t0, 22);
        write_tree_blob(bw_ref, rt0, 22);

        const std::vector<uint8_t> blob = {0xDE, 0xAD, 0xBE, 0xEF, 0x42};
        const std::vector<uint8_t> payload = encode_sample_object(
            "HeroSprite", true, -1234, 888, 12.5f, -7.25f, {{7, "alpha"}, {99, "beta-item"}}, blob, 0x0055AA33);
        const std::vector<uint8_t> sf_bytes = build_v22_custom(
            false, "6000.0.60f1", {{1001, bw0.buf, "", "", ""}},
            {{-2, bw_ref.buf, "RefPayload", "Game.NS", "Game.Asm"}}, {{100, 0, payload}});

        std::string err1, err2;
        auto sf1 = SerializedFile::open(std::make_unique<MemoryFile>(sf_bytes), "dedup_a.assets", nullptr, &err1);
        auto sf2 = SerializedFile::open(std::make_unique<MemoryFile>(sf_bytes), "dedup_b.assets", nullptr, &err2);
        expect(sf1 && sf2, "dedup: both SerializedFiles open (" + err1 + " / " + err2 + ")");
        if (sf1 && sf2) {
            const ObjectInfo* o1 = sf1->find(100);
            const ObjectInfo* o2 = sf2->find(100);
            expect(o1 && o2, "dedup: objects found in both files");
            if (o1 && o2) {
                const TypeLayout& l1 = sf1->layout(*o1);
                const TypeLayout& l2 = sf2->layout(*o2);
                expect(l1.tree != nullptr && l1.tree == l2.tree,
                       "dedup: identical embedded types_ share exact const TypeTree*");
            }
            expect(sf1->types()[0].tree.get() == sf2->types()[0].tree.get(),
                   "dedup: SerializedType::tree pointers match");
            expect(sf1->types()[0].tree.use_count() == 2, "dedup: shared_ptr refcount == 2 across 2 files");
            expect(!sf1->ref_types().empty() && !sf2->ref_types().empty() &&
                       sf1->ref_types()[0].tree.get() == sf2->ref_types()[0].tree.get(),
                   "dedup: identical embedded ref_types_ share exact const TypeTree*");
            expect(sf1->ref_types()[0].tree.use_count() == 2, "dedup: ref_type shared_ptr refcount == 2");
        }
    }

    // 2. Identical raw blob bytes with different class_id or different common_strings do NOT falsely share pointers.
    {
        // 2a: Different class_id with identical raw blob bytes.
        TypeTree t = make_sample_tree(false);
        ByteWriter bw(false);
        write_tree_blob(bw, t, 22);
        const std::vector<uint8_t> sf_cid1 = build_v22_custom(false, "6000.0.60f1", {{4101, bw.buf, "", "", ""}}, {}, {});
        const std::vector<uint8_t> sf_cid2 = build_v22_custom(false, "6000.0.60f1", {{4102, bw.buf, "", "", ""}}, {}, {});
        auto f1 = SerializedFile::open(std::make_unique<MemoryFile>(sf_cid1), "cid1.assets", nullptr);
        auto f2 = SerializedFile::open(std::make_unique<MemoryFile>(sf_cid2), "cid2.assets", nullptr);
        expect(f1 && f2, "dedup diff class_id: both open");
        if (f1 && f2) {
            expect(f1->types()[0].tree.get() != f2->types()[0].tree.get(),
                   "dedup: identical blob with different class_id does NOT share TypeTree*");
            expect_eq(f1->types()[0].tree->class_id, 4101, "dedup: f1 class_id == 4101");
            expect_eq(f2->types()[0].tree->class_id, 4102, "dedup: f2 class_id == 4102");
        }

        // 2b: Same raw blob bytes with high-bit common string offset resolving differently across schemas.
        ByteWriter common_blob(false);
        const std::string local_s = std::string("MyObj\0Base\0int\0", 15);
        common_blob.i32(2);
        common_blob.i32(static_cast<int32_t>(local_s.size()));
        // Node 0: MyObj Base
        common_blob.i16(1); common_blob.u8(0); common_blob.u8(0);
        common_blob.u32(0); common_blob.u32(6); common_blob.i32(-1); common_blob.i32(0); common_blob.u32(0); common_blob.u64(0);
        // Node 1: int <common offset 4>
        common_blob.i16(1); common_blob.u8(1); common_blob.u8(0);
        common_blob.u32(11); common_blob.u32(0x80000004u); common_blob.i32(4); common_blob.i32(1); common_blob.u32(0); common_blob.u64(0);
        common_blob.raw(local_s.data(), local_s.size());

        const std::vector<uint8_t> sf_common_bytes =
            build_v22_custom(false, "6000.0.60f1", {{4201, common_blob.buf, "", "", ""}}, {}, {});

        DedupMemFS fs_a, fs_b, fs_a2;
        fs_a.put("schemas/6000.0.60f1.bin", build_rtts_common_schema("6000.0.60f1", {{4, "m_Alpha"}}));
        fs_b.put("schemas/6000.0.60f1.bin", build_rtts_common_schema("6000.0.60f1", {{4, "m_Beta"}}));
        fs_a2.put("schemas/6000.0.60f1.bin", build_rtts_common_schema("6000.0.60f1", {{4, "m_Alpha"}}));
        SchemaSet schemas_a(fs_a, "schemas");
        SchemaSet schemas_b(fs_b, "schemas");
        SchemaSet schemas_a2(fs_a2, "schemas");

        auto fa = SerializedFile::open(std::make_unique<MemoryFile>(sf_common_bytes), "common_a", &schemas_a);
        auto fb = SerializedFile::open(std::make_unique<MemoryFile>(sf_common_bytes), "common_b", &schemas_b);
        auto fa2 = SerializedFile::open(std::make_unique<MemoryFile>(sf_common_bytes), "common_a2", &schemas_a2);
        expect(fa && fb && fa2, "dedup common_strings: all three files open");
        if (fa && fb && fa2) {
            expect(fa->types()[0].tree.get() != fb->types()[0].tree.get(),
                   "dedup: identical blob with different common_strings does NOT share TypeTree*");
            expect_eq(std::string(fa->types()[0].tree->name(1)), std::string("m_Alpha"),
                      "dedup: schema A resolves common offset 4 -> m_Alpha");
            expect_eq(std::string(fb->types()[0].tree->name(1)), std::string("m_Beta"),
                      "dedup: schema B resolves common offset 4 -> m_Beta");
            expect(fa->types()[0].tree.get() == fa2->types()[0].tree.get(),
                   "dedup: separate SchemaSets with identical common_strings DO share TypeTree*");
        }
    }

    // 3. Big-endian vs little-endian embedded TypeTree blobs work and deduplicate accurately.
    {
        TypeTree t_simple;
        t_simple.class_id = 4301;
        t_simple.add_node(0, "EndianBox", "Base", -1, 0, 1, 0);
        t_simple.add_node(1, "int", "m_A", 4, 0, 1, 0);
        t_simple.add_node(1, "SInt16", "m_B", 2, kAlignFlag, 1, 0);
        expect(t_simple.finish(), "endian test tree finish()", false);

        struct EndianBox {
            int32_t a = 0;
            int32_t b = 0;
        };
        const Field kBoxFields[] = {
            RADICAL_SER_FIELD(EndianBox, "m_A", I32, a),
            RADICAL_SER_FIELD(EndianBox, "m_B", I32, b),
        };
        const FieldTable kBoxTable = {"EndianBox", kBoxFields, 2};

        ByteWriter be_blob(true), le_blob(false);
        write_tree_blob(be_blob, t_simple, 22);
        write_tree_blob(le_blob, t_simple, 22);

        ByteWriter be_obj(true), le_obj(false);
        be_obj.i32(0x12345678);
        be_obj.i16(-321);
        be_obj.align(4);
        le_obj.i32(0x12345678);
        le_obj.i16(-321);
        le_obj.align(4);

        const std::vector<uint8_t> be_file =
            build_v22_custom(true, "6000.0.60f1", {{4301, be_blob.buf, "", "", ""}}, {}, {{7, 0, be_obj.buf}});
        const std::vector<uint8_t> le_file =
            build_v22_custom(false, "6000.0.60f1", {{4301, le_blob.buf, "", "", ""}}, {}, {{7, 0, le_obj.buf}});

        auto sf_be1 = SerializedFile::open(std::make_unique<MemoryFile>(be_file), "be1.assets", nullptr);
        auto sf_be2 = SerializedFile::open(std::make_unique<MemoryFile>(be_file), "be2.assets", nullptr);
        auto sf_le1 = SerializedFile::open(std::make_unique<MemoryFile>(le_file), "le1.assets", nullptr);
        auto sf_le2 = SerializedFile::open(std::make_unique<MemoryFile>(le_file), "le2.assets", nullptr);
        expect(sf_be1 && sf_be2 && sf_le1 && sf_le2, "dedup endian: all 4 BE/LE files open");
        if (sf_be1 && sf_be2 && sf_le1 && sf_le2) {
            expect(sf_be1->big_endian() && !sf_le1->big_endian(), "dedup endian: big_endian flags preserved");
            expect(sf_be1->types()[0].tree.get() == sf_be2->types()[0].tree.get(),
                   "dedup endian: two BE files share exact TypeTree*");
            expect(sf_le1->types()[0].tree.get() == sf_le2->types()[0].tree.get(),
                   "dedup endian: two LE files share exact TypeTree*");

            auto verify_box = [&](const SerializedFile& sf, const char* tag) {
                const ObjectInfo* o = sf.find(7);
                expect(o != nullptr, std::string(tag) + ": object 7 exists");
                if (!o) return;
                std::vector<uint8_t> raw;
                expect(sf.read_object(*o, raw), std::string(tag) + ": read_object succeeds");
                const TypeLayout& l = sf.layout(*o);
                auto prog = Program::compile(*l.tree, kBoxTable, nullptr);
                EndianBox box;
                ByteReader br(raw.data(), raw.size(), sf.big_endian());
                expect(prog && prog->run(br, &box, sf.object_offset(*o)) && br.remaining() == 0,
                       std::string(tag) + ": Program::run succeeds");
                expect_eq(box.a, 0x12345678, (std::string(tag) + ": m_A").c_str());
                expect_eq(box.b, -321, (std::string(tag) + ": m_B").c_str());
            };
            verify_box(*sf_be1, "BE1");
            verify_box(*sf_be2, "BE2");
            verify_box(*sf_le1, "LE1");
            verify_box(*sf_le2, "LE2");
        }
    }

    // 4. Closing all SerializedFiles expires the interned weak_ptr and prunes buckets without leaking.
    {
        TypeTree::prune_intern_cache();
        const auto empty_stats = TypeTree::intern_cache_stats();
        expect_eq(empty_stats.live_entries, size_t(0), "dedup lifecycle: cache starts empty after prune");
        expect_eq(empty_stats.bucket_count, size_t(0), "dedup lifecycle: bucket_count == 0 after prune");

        TypeTree t = make_sample_tree(false);
        ByteWriter bw(false);
        write_tree_blob(bw, t, 22);
        const std::vector<uint8_t> sf_bytes = build_v22_custom(false, "6000.0.60f1", {{4401, bw.buf, "", "", ""}}, {}, {});

        std::weak_ptr<const TypeTree> wp;
        {
            auto sf1 = SerializedFile::open(std::make_unique<MemoryFile>(sf_bytes), "life1", nullptr);
            auto sf2 = SerializedFile::open(std::make_unique<MemoryFile>(sf_bytes), "life2", nullptr);
            expect(sf1 && sf2, "dedup lifecycle: both files open");
            if (sf1 && sf2) {
                wp = sf1->types()[0].tree;
                expect(!wp.expired(), "dedup lifecycle: weak_ptr live while both files open");
                expect_eq(TypeTree::intern_cache_stats().live_entries, size_t(1),
                          "dedup lifecycle: 1 live interned entry");
                sf1.reset();
                expect(!wp.expired(), "dedup lifecycle: weak_ptr stays live while second file holds it");
            }
        }
        expect(wp.expired(), "dedup lifecycle: weak_ptr expires once all referencing SerializedFiles close");
        TypeTree::prune_intern_cache();
        const auto after_prune = TypeTree::intern_cache_stats();
        expect_eq(after_prune.live_entries, size_t(0), "dedup lifecycle: 0 live entries after prune");
        expect_eq(after_prune.bucket_count, size_t(0), "dedup lifecycle: 0 buckets after prune");

        // Automatic periodic sweep: creating and immediately dropping 300 distinct expired trees must
        // sweep old buckets automatically so bucket_count stays bounded (< 256).
        for (int32_t cid = 20000; cid < 20300; ++cid) {
            const std::vector<uint8_t> bytes = build_v22_custom(false, "6000.0.60f1", {{cid, bw.buf, "", "", ""}}, {}, {});
            auto tmp = SerializedFile::open(std::make_unique<MemoryFile>(bytes), "sweep", nullptr);
            expect(tmp != nullptr, "dedup sweep: temp file opens", false);
        }
        const auto sweep_stats = TypeTree::intern_cache_stats();
        expect_eq(sweep_stats.live_entries, size_t(0), "dedup sweep: 0 live entries after all temp files closed");
        expect(sweep_stats.bucket_count < 256, "dedup sweep: automatic periodic sweep keeps expired buckets bounded");
        TypeTree::prune_intern_cache();
    }

    // 5 & 6. AssetDatabase: shared Program survival across partial close + eviction on full close +
    //        multi-file single bundle eviction + deduplicated memory_stats().file_types.
    {
        TypeTree t0 = make_sample_tree(false);
        ByteWriter bw0(false);
        write_tree_blob(bw0, t0, 22);
        const std::vector<uint8_t> blob = {1, 2, 3, 4, 5};
        const std::vector<uint8_t> payload_a = encode_sample_object(
            "HeroSprite", true, -1234, 888, 12.5f, -7.25f, {{7, "alpha"}, {99, "beta-item"}}, blob, 0x0055AA33);
        const std::vector<uint8_t> payload_b = encode_sample_object(
            "HeroSprite", true, -1234, 999, 12.5f, -7.25f, {{7, "alpha"}, {99, "beta-item"}}, blob, 0x0055AA33);

        const std::vector<uint8_t> sf_a_bytes =
            build_v22_custom(false, "6000.0.60f1", {{1001, bw0.buf, "", "", ""}}, {}, {{100, 0, payload_a}});
        const std::vector<uint8_t> sf_b_bytes =
            build_v22_custom(false, "6000.0.60f1", {{1001, bw0.buf, "", "", ""}}, {}, {{100, 0, payload_b}});

        auto b1 = Bundle::open(std::make_shared<MemoryFile>(
            build_unityfs_lz4_bundle({{"CAB-dedup-1", 4, sf_a_bytes}}, 16 * 1024, false, false)));
        auto b2 = Bundle::open(std::make_shared<MemoryFile>(
            build_unityfs_lz4_bundle({{"CAB-dedup-2", 4, sf_b_bytes}}, 16 * 1024, false, false)));
        expect(b1 && b2, "dedup db: bundles open");

        DedupMemFS fs;
        AssetDatabase db(fs, "data", "schemas");
        expect(db.mount_bundle(b1), "dedup db: mount b1");
        SerializedFile* sf1 = db.file("CAB-dedup-1");
        expect(sf1 != nullptr, "dedup db: sf1 opens");
        const size_t single_file_types = db.memory_stats().file_types.requested;
        const size_t tree_bytes = sf1 ? sf1->types()[0].tree->memory_bytes().requested : 0;
        expect(tree_bytes > 0, "dedup db: single TypeTree reports non-zero memory_bytes");

        expect(db.mount_bundle(b2), "dedup db: mount b2");
        SerializedFile* sf2 = db.file("CAB-dedup-2");
        expect(sf2 != nullptr, "dedup db: sf2 opens");
        if (sf1 && sf2) {
            expect(sf1->types()[0].tree.get() == sf2->types()[0].tree.get(),
                   "dedup db: sf1 and sf2 share exact embedded TypeTree*");

            // Requirement 6: AssetDatabase::memory_stats().file_types counts shared TypeTrees once.
            const size_t two_file_types = db.memory_stats().file_types.requested;
            expect(two_file_types < 2 * single_file_types,
                   "dedup db: two-file file_types < 2x single-file file_types");
            expect(two_file_types - single_file_types < tree_bytes,
                   "dedup db: adding second file with shared TypeTree does not add TypeTree bytes again");

            // Requirement 5: Program is shared and survives closing sf1 while sf2 stays open.
            const ObjectInfo* o1 = sf1->find(100);
            const ObjectInfo* o2 = sf2->find(100);
            expect(o1 && o2, "dedup db: objects 100 found in both files");
            if (o1 && o2) {
                const Program* p1 = db.program(sf1, *o1, kAssetTable);
                const Program* p2 = db.program(sf2, *o2, kAssetTable);
                expect(p1 != nullptr && p1 == p2, "dedup db: shared TypeTree compiles to single Program*");
                expect(db.memory_stats().programs.requested > 0, "dedup db: programs memory non-zero");

                DecodedAsset a1;
                expect(db.load_into(ObjectHandle{sf1, o1}, kAssetTable, &a1), "dedup db: load from sf1 succeeds");
                verify_decoded_asset(a1, sf1->object_offset(*o1), payload_a, blob, 888, "dedup db sf1");

                // Unmount b1 (closes sf1); sf2 still holds the shared TypeTree*, so Program must survive.
                db.unmount_bundle(b1, /*close_files=*/true);
                expect(db.program(sf2, *o2, kAssetTable) == p1,
                       "dedup db: closing first file preserves shared compiled Program* for surviving file");
                DecodedAsset a2;
                expect(db.load_into(ObjectHandle{sf2, o2}, kAssetTable, &a2),
                       "dedup db: load from sf2 succeeds after closing sf1");
                verify_decoded_asset(a2, sf2->object_offset(*o2), payload_b, blob, 999, "dedup db sf2");

                // Unmount b2 (closes last referencing file); Program must now be evicted cleanly.
                db.unmount_bundle(b2, /*close_files=*/true);
                expect_eq(db.memory_stats().programs.requested, size_t(0),
                          "dedup db: closing last referencing file evicts compiled Program");
            }
        }

        // Single bundle containing TWO SerializedFiles sharing the same TypeTree*: unmounting that
        // bundle must evict the compiled Program (no mutual self-keep between closing siblings).
        auto b_pair = Bundle::open(std::make_shared<MemoryFile>(build_unityfs_lz4_bundle(
            {{"CAB-pair-a", 4, sf_a_bytes}, {"CAB-pair-b", 4, sf_b_bytes}}, 16 * 1024, false, false)));
        expect(b_pair != nullptr && db.mount_bundle(b_pair), "dedup db pair: mount two-file bundle");
        SerializedFile* pfa = db.file("CAB-pair-a");
        SerializedFile* pfb = db.file("CAB-pair-b");
        expect(pfa && pfb && pfa->types()[0].tree.get() == pfb->types()[0].tree.get(),
               "dedup db pair: sibling files in one bundle share TypeTree*");
        if (pfa && pfb) {
            const Program* pa = db.program(pfa, *pfa->find(100), kAssetTable);
            const Program* pb = db.program(pfb, *pfb->find(100), kAssetTable);
            expect(pa != nullptr && pa == pb, "dedup db pair: sibling files share single Program*");
        }
        db.unmount_bundle(b_pair, /*close_files=*/true);
        expect_eq(db.memory_stats().programs.requested, size_t(0),
                  "dedup db pair: unmounting multi-file bundle evicts shared Program cleanly");
    }

    // 7. Multi-threaded stress test: concurrent cold-miss opens deduplicate to one canonical TypeTree*.
    {
        TypeTree::prune_intern_cache();
        TypeTree t0 = make_sample_tree(false);
        TypeTree rt0 = make_ref_tree();
        ByteWriter bw0(false), bw_ref(false);
        write_tree_blob(bw0, t0, 22);
        write_tree_blob(bw_ref, rt0, 22);

        constexpr int kThreads = 8;
        constexpr int kRounds = 16;
        for (int round = 0; round < kRounds; ++round) {
            const int32_t cid = 30000 + round;
            const std::vector<uint8_t> sf_bytes = build_v22_custom(
                false, "6000.0.60f1", {{cid, bw0.buf, "", "", ""}},
                {{-10 - round, bw_ref.buf, "RefPayload", "Game.NS", "Game.Asm"}}, {});

            std::atomic<int> ready{0};
            std::atomic<bool> go{false};
            std::vector<std::unique_ptr<SerializedFile>> results(kThreads);
            std::vector<std::thread> workers;
            workers.reserve(kThreads);
            for (int t = 0; t < kThreads; ++t) {
                workers.emplace_back([&, t]() {
                    ready.fetch_add(1, std::memory_order_acq_rel);
                    while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
                    results[t] = SerializedFile::open(std::make_unique<MemoryFile>(sf_bytes),
                                                      "mt_" + std::to_string(round) + "_" + std::to_string(t), nullptr);
                });
            }
            while (ready.load(std::memory_order_acquire) < kThreads) std::this_thread::yield();
            go.store(true, std::memory_order_release);
            for (auto& th : workers) th.join();

            const TypeTree* canonical_type = nullptr;
            const TypeTree* canonical_ref = nullptr;
            bool all_ok = true;
            for (int t = 0; t < kThreads; ++t) {
                if (!results[t] || results[t]->types().empty() || results[t]->ref_types().empty() ||
                    !results[t]->types()[0].tree || !results[t]->ref_types()[0].tree) {
                    all_ok = false;
                    break;
                }
                const TypeTree* tp = results[t]->types()[0].tree.get();
                const TypeTree* rp = results[t]->ref_types()[0].tree.get();
                if (!canonical_type) canonical_type = tp;
                if (!canonical_ref) canonical_ref = rp;
                if (tp != canonical_type || rp != canonical_ref) all_ok = false;
            }
            expect(all_ok, "dedup MT round " + std::to_string(round) + ": all threads get identical canonical TypeTree*",
                   false);
            if (all_ok) {
                expect(results[0]->types()[0].tree.use_count() == long(kThreads),
                       "dedup MT round " + std::to_string(round) + ": canonical type use_count == kThreads", false);
                expect(results[0]->ref_types()[0].tree.use_count() == long(kThreads),
                       "dedup MT round " + std::to_string(round) + ": canonical ref_type use_count == kThreads",
                       false);
            }
        }
        TypeTree::prune_intern_cache();
        expect_eq(TypeTree::intern_cache_stats().live_entries, size_t(0),
                  "dedup MT: all interned entries released after stress test");
    }
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_v22_serialized_file_and_program();
    test_lz4_unityfs_bundle();
    test_bundle_cache_boost_oom_and_asset_db_mount();
    test_bundle_coalesced_read_ahead_and_self_cached();
    test_large_uncompressed_and_mixed_unityfs_bundle();
    test_malformed_bounds();
    test_skip_node_aligned_scalar_vectors();
    test_monobehaviour_embedded_typetree_remainder();
    test_embedded_typetree_dedup();
    return summary("bundle_and_typetree");
}
