// Generic type-tree walker: decodes any object into a dynamic value tree, for the dump tool and
// for debugging. The typed loaders in program.h are the fast path; this one reads everything.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "serialize/io.h"
#include "serialize/typetree.h"

namespace radical::serialize {

struct SerializedType;

struct Value {
    enum class Kind : uint8_t { Empty, Bool, Int, UInt, Float, String, Bytes, Array, Object };
    Kind kind = Kind::Empty;
    uint32_t node = kNoNode;  // the type-tree node this value was read with
    union {
        bool b;
        int64_t i;
        uint64_t u;
        double f;
    };
    std::string s;             // String and Bytes payload
    std::vector<Value> items;  // Array elements, Object fields (in tree order)

    Value() : u(0) {}
    // Field of an Object by name, or nullptr.
    const Value* field(const TypeTree& t, const char* name) const;
};

struct WalkOptions {
    // Format 20+ ref types, for ReferencedObjectData nodes (SerializeReference fields).
    const std::vector<SerializedType>* ref_types = nullptr;
};

struct WalkResult {
    bool ok = false;
    size_t consumed = 0;  // bytes read from the start of the object
    std::string error;    // with the field path where reading failed
};

// Reads the object at r's position with the tree's root node.
WalkResult walk(const TypeTree& t, ByteReader& r, Value& out, const WalkOptions& opt = WalkOptions());
// Skips one node's bytes without building values. False on a read error.
bool skip_node(const TypeTree& t, uint32_t node, ByteReader& r);

// Indented text: "name (type) = value", arrays show at most max_items elements.
void print_value(std::FILE* out, const TypeTree& t, const Value& v, int indent, size_t max_items);

// Canonical form used by the verification script: one "path=value" line per leaf, arrays as
// "path[]=count" followed by their elements, byte runs as "path=bytes:<len>:<crc32 hex>".
// Floats print as %.9g (double %.17g), strings quoted with non-printable bytes as \xHH.
void canonical_lines(const TypeTree& t, const Value& root, std::string& out);

uint64_t fnv1a64(const void* data, size_t len, uint64_t h = 0xcbf29ce484222325ull);
// CRC-32 (zlib's polynomial), continuing from crc.
uint32_t crc32(const void* data, size_t len, uint32_t crc = 0);

}  // namespace radical::serialize
