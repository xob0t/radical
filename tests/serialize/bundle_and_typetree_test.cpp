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
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "lz4.h"
#include "serialize/asset_db.h"
#include "serialize/bundle.h"
#include "serialize/io.h"
#include "serialize/program.h"
#include "serialize/serialized_file.h"
#include "serialize/typetree.h"
#include "serialize/value.h"
#include "test_assert.h"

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

}  // namespace

int main() {
    test_v22_serialized_file_and_program();
    test_lz4_unityfs_bundle();
    test_bundle_cache_boost_oom_and_asset_db_mount();
    test_bundle_coalesced_read_ahead_and_self_cached();
    test_malformed_bounds();
    test_skip_node_aligned_scalar_vectors();
    return summary("bundle_and_typetree");
}
