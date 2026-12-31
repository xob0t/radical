// Unity type trees: the field layout of a serialized class, as a flat pre-order node list.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/heap_bytes.h"
#include "serialize/io.h"

namespace radical::serialize {

// How a node's bytes are read, decided from its type name.
enum class Prim : uint8_t {
    None,          // a class (fields are its children) or a vector/map (first child is "Array")
    Bool,
    SInt8,
    UInt8,
    Char,
    SInt16,
    UInt16,
    SInt32,
    UInt32,
    SInt64,
    UInt64,
    Float,
    Double,
    String,        // int32 length, bytes, align 4
    TypelessData,  // int32 length, bytes
};

const char* prim_name(Prim p);
// Byte size of a fixed-size scalar, 0 for anything else.
int prim_size(Prim p);
inline bool prim_is_scalar(Prim p) { return p != Prim::None && p != Prim::String && p != Prim::TypelessData; }
Prim prim_from_type(const char* type);

constexpr uint32_t kAlignFlag = 0x4000;  // meta flag: align the stream to 4 after this node
constexpr uint32_t kNoNode = 0xFFFFFFFFu;

struct TypeNode {
    uint32_t type = 0;      // offset into TypeTree::strings
    uint32_t name = 0;
    int32_t byte_size = 0;  // -1 for variable-size nodes
    uint32_t meta_flag = 0;
    uint32_t end = 0;       // index one past this node's subtree
    int16_t version = 0;
    uint8_t level = 0;
    uint8_t type_flags = 0;
    Prim prim = Prim::None;
    bool is_vector = false;  // first child is an "Array" node (vector, map, set, staticvector...)
    bool aligned() const { return (meta_flag & kAlignFlag) != 0; }
};

class TypeTree {
public:
    std::vector<TypeNode> nodes;
    std::string strings;  // NUL-separated names, referenced by offset
    int32_t class_id = 0;

    const char* type(uint32_t i) const { return strings.c_str() + nodes[i].type; }
    const char* name(uint32_t i) const { return strings.c_str() + nodes[i].name; }
    uint32_t first_child(uint32_t i) const {
        return i + 1 < nodes[i].end ? i + 1 : kNoNode;
    }
    uint32_t next_sibling(uint32_t parent, uint32_t child) const {
        return nodes[child].end < nodes[parent].end ? nodes[child].end : kNoNode;
    }
    uint32_t child_count(uint32_t i) const;
    // The child of i named name, or kNoNode.
    uint32_t find_child(uint32_t i, const char* name) const;
    // For a vector node: the element ("data") node under its Array child.
    uint32_t vector_element(uint32_t i) const;
    // True when the vector's elements are padded to 4 after the run (the Array child is aligned).
    bool vector_aligned(uint32_t i) const;

    uint32_t add_string(const char* s);
    // Appends a node; call finish() after the last one.
    void add_node(uint8_t level, const char* type, const char* name, int32_t byte_size, uint32_t meta_flag,
                  int16_t version, uint8_t type_flags);
    // Computes subtree ends, primitive kinds and the layout hash. False if the levels are malformed.
    bool finish();

    // Unity's OldTypeHash of this tree: MD4 over each node's type and name, then byte size,
    // is-array, version and the align flag as int32 (see the drifter-vita builder's typehash.py).
    const uint8_t* layout_hash() const { return hash_; }

    // Parses an embedded type tree blob (format 10 and 12+). Strings with the high bit set come
    // from the common string table (offset -> string), which the schema provides.
    static bool parse_blob(ByteReader& r, uint32_t format, const std::unordered_map<uint32_t, std::string>* common,
                           TypeTree& out);

    // Zero-allocation exact comparison against an embedded type tree blob (starting at node_count).
    // Validates class_id, node_count, and every node's version, level, type_flags, byte_size,
    // meta_flag, type string, and name string identically to parse_blob().
    bool matches_blob(const uint8_t* blob, size_t blob_len, uint32_t format, bool big_endian,
                      const std::unordered_map<uint32_t, std::string>* common, int32_t expected_class_id) const;

    // Parses an embedded type tree blob and returns a deduplicated shared_ptr<const TypeTree>
    // from a process-wide thread-safe weak-reference intern cache. On cache hit, advances `r` past
    // the blob without allocating or recomputing MD4.
    static std::shared_ptr<const TypeTree> parse_blob_interned(
        ByteReader& r, uint32_t format, const std::unordered_map<uint32_t, std::string>* common, int32_t class_id);

    struct InternCacheStats {
        size_t live_entries = 0;
        size_t bucket_count = 0;
    };
    static InternCacheStats intern_cache_stats();
    static void prune_intern_cache();

    HeapBytes memory_bytes() const;

private:
    std::unordered_map<std::string, uint32_t> string_index_;
    uint8_t hash_[16] = {};
};

// MD4 (RFC 1320), used for Unity's type hashes.
void md4(const void* data, size_t len, uint8_t out[16]);

class Md4 {
public:
    Md4();
    void update(const void* data, size_t len);
    void final(uint8_t out[16]);

private:
    void block(const uint8_t* p);
    uint32_t s_[4];
    uint64_t len_ = 0;
    uint8_t buf_[64];
    size_t buf_len_ = 0;
};

}  // namespace radical::serialize
