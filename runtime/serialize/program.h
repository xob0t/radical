// Typed loading through compiled read programs.
//
// A C++ struct describes the fields it wants with a FieldTable: dotted field paths (relative to
// the object root) mapped to member offsets. At load time the compiler walks the class's type
// tree for the file's Unity version and turns it into a flat list of ops: read a scalar into
// offset X (converting from whatever width the tree has), read a string, read an array through
// a sub-program per element, skip N fixed bytes, skip a variable node, align. Fields the struct
// doesn't name are skipped; fields the tree lacks keep the struct's defaults and are logged once
// (per compile, and a program is compiled once per type). A path may list alternatives with '|'
// ("m_ParsedForm.m_Name|m_Name") for fields that moved between versions; the first one that
// exists with a compatible type wins.
//
// Programs are plain data, executed without exceptions or RTTI.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "serialize/io.h"
#include "serialize/typetree.h"

namespace radical::serialize {

enum class FieldKind : uint8_t {
    Bool, I8, U8, I16, U16, I32, U32, I64, U64, F32, F64,  // scalars (converted from the tree's type)
    String,   // std::string, from a string node
    Bytes,    // std::vector<uint8_t>, from TypelessData, a byte vector or a string
    BlobRef,  // serialize::BlobRef: where the bytes lie in the file; not copied
    RawSpan,  // serialize::BlobRef: file offset and byte size of any serialized node; skipped without decoding
    Struct,   // a nested struct described by Field::sub
    Array,    // a std::vector<Elem> described by Field::array
};

struct FieldTable;

struct ArrayOps {
    const FieldTable* elem;  // the element's fields, paths relative to the element; "" = the element itself
    void (*resize)(void* vec, size_t n);
    void* (*at)(void* vec, size_t i);
};

struct Field {
    const char* path;
    FieldKind kind;
    uint32_t offset;
    const FieldTable* sub = nullptr;    // Struct
    const ArrayOps* array = nullptr;    // Array
    bool optional = false;              // no warning when the tree lacks it (version-specific fields)
};

struct FieldTable {
    const char* name;
    const Field* fields;
    uint32_t count;
};

// Field-table helper macros for declaring serialize::Field entries in loaders.
#define RADICAL_SER_OFF(T, member) static_cast<uint32_t>(offsetof(T, member))
#define RADICAL_SER_FIELD(T, path, kind, member) \
    ::radical::serialize::Field{path, ::radical::serialize::FieldKind::kind, RADICAL_SER_OFF(T, member)}
#define RADICAL_SER_FIELD_OPT(T, path, kind, member)                                                  \
    ::radical::serialize::Field{path, ::radical::serialize::FieldKind::kind, RADICAL_SER_OFF(T, member), \
                                nullptr, nullptr, true}
#define RADICAL_SER_STRUCT(T, path, member, sub_table) \
    ::radical::serialize::Field{path, ::radical::serialize::FieldKind::Struct, RADICAL_SER_OFF(T, member), sub_table}
#define RADICAL_SER_STRUCT_OPT(T, path, member, sub_table)                                                    \
    ::radical::serialize::Field{path, ::radical::serialize::FieldKind::Struct, RADICAL_SER_OFF(T, member),    \
                                sub_table, nullptr, true}
#define RADICAL_SER_ARRAY(T, path, member, ops)                                                            \
    ::radical::serialize::Field{path, ::radical::serialize::FieldKind::Array, RADICAL_SER_OFF(T, member),  \
                                nullptr, ops}
#define RADICAL_SER_ARRAY_OPT(T, path, member, ops)                                                        \
    ::radical::serialize::Field{path, ::radical::serialize::FieldKind::Array, RADICAL_SER_OFF(T, member),  \
                                nullptr, ops, true}

// Bytes inside an object, by absolute file offset.
struct BlobRef {
    uint64_t file_offset = 0;
    uint32_t size = 0;
};

// ArrayOps callbacks for a std::vector (not vector<bool>). Plain functions, so tables of
// ArrayOps are constant-initialized: `const ArrayOps ops = {&elem, vec_resize<V>, vec_at<V>};`
template <class Vec>
void vec_resize(void* v, size_t n) {
    static_cast<Vec*>(v)->resize(n);
}
template <class Vec>
void* vec_at(void* v, size_t i) {
    return &(*static_cast<Vec*>(v))[i];
}

enum class OpCode : uint8_t {
    Scalar,      // read src prim, store as dst kind at offset
    String,      // std::string at offset
    Bytes,       // std::vector<uint8_t> at offset (arg: 0 = length-prefixed run)
    BlobRef,     // BlobRef at offset
    RawSpan,     // BlobRef at offset: skip node arg and record its [start, end) byte span
    Array,       // std::vector at offset; arg = block index of the element program, ptr = ArrayOps
    SkipFixed,   // skip arg bytes
    SkipString,  // length-prefixed run, then align
    SkipVector,  // count, then count * arg bytes
    SkipNode,    // interpret the node arg of the tree (variable layout)
    Align,       // align to 4
};

struct Op {
    OpCode code;
    Prim src = Prim::None;
    FieldKind dst = FieldKind::Bool;
    bool align = false;  // align to 4 after this op
    uint32_t offset = 0;
    uint32_t arg = 0;
    const ArrayOps* array = nullptr;
};

class Program {
public:
    // Compiles a program reading tree (from its root) into a struct described by table.
    // Missing fields are logged with context (e.g. "Camera @ 6000.0.60f1"); null context = quiet.
    static std::unique_ptr<Program> compile(const TypeTree& tree, const FieldTable& table, const char* context);

    // Runs the program at r's position, filling the struct at dst. object_offset is the file
    // offset of r's byte 0 (for BlobRef). False on a read error (dst is left partly filled).
    bool run(ByteReader& r, void* dst, uint64_t object_offset) const;
    // Like run(), but stops after the last root op that populates a field (skipping trailing
    // unread fields). Use when the caller does not need r positioned at the object's end.
    bool run_fields(ByteReader& r, void* dst, uint64_t object_offset) const;

    size_t op_count() const;
    // Readable listing, for debugging.
    std::string describe() const;
    HeapBytes memory_bytes() const {
        HeapBytes h;
        h.add(sizeof(Program));
        h.add(blocks_.capacity() * sizeof(std::vector<Op>));
        for (const auto& b : blocks_) h.add(b.capacity() * sizeof(Op));
        return h;
    }

private:
    bool run_block(uint32_t block, size_t limit, ByteReader& r, uint8_t* dst, uint64_t object_offset) const;
    const TypeTree* tree_ = nullptr;
    std::vector<std::vector<Op>> blocks_;  // block 0 is the root
    size_t active_root_ops_ = 0;           // prefix of blocks_[0] ending at the last non-skip op
    friend struct Compiler;
};

}  // namespace radical::serialize
