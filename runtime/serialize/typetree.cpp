#include "serialize/typetree.h"

#include <cstring>

namespace radical::serialize {

namespace {

struct PrimName {
    const char* name;
    Prim prim;
};

const PrimName kPrims[] = {
    {"bool", Prim::Bool},
    {"SInt8", Prim::SInt8},
    {"UInt8", Prim::UInt8},
    {"char", Prim::Char},
    {"short", Prim::SInt16},
    {"SInt16", Prim::SInt16},
    {"unsigned short", Prim::UInt16},
    {"UInt16", Prim::UInt16},
    {"int", Prim::SInt32},
    {"SInt32", Prim::SInt32},
    {"unsigned int", Prim::UInt32},
    {"UInt32", Prim::UInt32},
    {"Type*", Prim::UInt32},
    {"long long", Prim::SInt64},
    {"SInt64", Prim::SInt64},
    {"unsigned long long", Prim::UInt64},
    {"UInt64", Prim::UInt64},
    {"FileSize", Prim::UInt64},
    {"float", Prim::Float},
    {"double", Prim::Double},
    {"string", Prim::String},
    {"TypelessData", Prim::TypelessData},
};

}  // namespace

Prim prim_from_type(const char* type) {
    for (const PrimName& p : kPrims)
        if (std::strcmp(p.name, type) == 0) return p.prim;
    return Prim::None;
}

const char* prim_name(Prim p) {
    switch (p) {
    case Prim::None: return "class";
    case Prim::Bool: return "bool";
    case Prim::SInt8: return "SInt8";
    case Prim::UInt8: return "UInt8";
    case Prim::Char: return "char";
    case Prim::SInt16: return "SInt16";
    case Prim::UInt16: return "UInt16";
    case Prim::SInt32: return "SInt32";
    case Prim::UInt32: return "UInt32";
    case Prim::SInt64: return "SInt64";
    case Prim::UInt64: return "UInt64";
    case Prim::Float: return "float";
    case Prim::Double: return "double";
    case Prim::String: return "string";
    case Prim::TypelessData: return "TypelessData";
    }
    return "?";
}

int prim_size(Prim p) {
    switch (p) {
    case Prim::Bool:
    case Prim::SInt8:
    case Prim::UInt8:
    case Prim::Char: return 1;
    case Prim::SInt16:
    case Prim::UInt16: return 2;
    case Prim::SInt32:
    case Prim::UInt32:
    case Prim::Float: return 4;
    case Prim::SInt64:
    case Prim::UInt64:
    case Prim::Double: return 8;
    default: return 0;
    }
}

uint32_t TypeTree::child_count(uint32_t i) const {
    uint32_t n = 0;
    for (uint32_t c = first_child(i); c != kNoNode; c = next_sibling(i, c)) ++n;
    return n;
}

HeapBytes TypeTree::memory_bytes() const {
    HeapBytes h;
    h.add(sizeof(TypeTree));
    h.add(nodes.capacity() * sizeof(TypeNode));
    h.add(string_heap_bytes(strings));
    h.add(string_index_.bucket_count() * sizeof(void*));
    for (const auto& kv : string_index_) {
        h.add(sizeof(void*) + sizeof(size_t) + sizeof(std::pair<const std::string, uint32_t>));
        h.add(string_heap_bytes(kv.first));
    }
    return h;
}

uint32_t TypeTree::find_child(uint32_t i, const char* want) const {
    for (uint32_t c = first_child(i); c != kNoNode; c = next_sibling(i, c))
        if (std::strcmp(name(c), want) == 0) return c;
    return kNoNode;
}

uint32_t TypeTree::vector_element(uint32_t i) const {
    uint32_t arr = first_child(i);
    if (arr == kNoNode) return kNoNode;
    uint32_t size = first_child(arr);
    if (size == kNoNode) return kNoNode;
    return next_sibling(arr, size);
}

bool TypeTree::vector_aligned(uint32_t i) const {
    uint32_t arr = first_child(i);
    return arr != kNoNode && nodes[arr].aligned();
}

uint32_t TypeTree::add_string(const char* s) {
    auto it = string_index_.find(s);
    if (it != string_index_.end()) return it->second;
    uint32_t off = static_cast<uint32_t>(strings.size());
    strings.append(s);
    strings.push_back('\0');
    string_index_.emplace(s, off);
    return off;
}

void TypeTree::add_node(uint8_t level, const char* type, const char* name, int32_t byte_size, uint32_t meta_flag,
                        int16_t version, uint8_t type_flags) {
    TypeNode n;
    n.type = add_string(type);
    n.name = add_string(name);
    n.level = level;
    n.byte_size = byte_size;
    n.meta_flag = meta_flag;
    n.version = version;
    n.type_flags = type_flags;
    nodes.push_back(n);
}

bool TypeTree::finish() {
    const uint32_t count = static_cast<uint32_t>(nodes.size());
    if (count == 0 || nodes[0].level != 0) return false;
    // Subtree ends: a node's subtree runs until the next node at its level or shallower.
    std::vector<uint32_t> stack;
    for (uint32_t i = 0; i < count; ++i) {
        if (i > 0 && nodes[i].level > nodes[i - 1].level + 1) return false;
        if (i > 0 && nodes[i].level == 0) return false;  // a second root
        while (!stack.empty() && nodes[stack.back()].level >= nodes[i].level) {
            nodes[stack.back()].end = i;
            stack.pop_back();
        }
        stack.push_back(i);
    }
    for (uint32_t i : stack) nodes[i].end = count;

    for (uint32_t i = 0; i < count; ++i) {
        TypeNode& n = nodes[i];
        n.prim = prim_from_type(type(i));
        uint32_t c = first_child(i);
        n.is_vector = n.prim == Prim::None && c != kNoNode && std::strcmp(type(c), "Array") == 0;
    }

    Md4 h;
    for (uint32_t i = 0; i < count; ++i) {
        const TypeNode& n = nodes[i];
        const char* t = type(i);
        const char* nm = name(i);
        h.update(t, std::strlen(t));
        h.update(nm, std::strlen(nm));
        int32_t v[4] = {n.byte_size, std::strcmp(t, "Array") == 0 ? 1 : 0, n.version,
                        static_cast<int32_t>(n.meta_flag & kAlignFlag)};
        uint8_t le[16];
        for (int k = 0; k < 4; ++k) {
            uint32_t u = static_cast<uint32_t>(v[k]);
            le[k * 4 + 0] = static_cast<uint8_t>(u);
            le[k * 4 + 1] = static_cast<uint8_t>(u >> 8);
            le[k * 4 + 2] = static_cast<uint8_t>(u >> 16);
            le[k * 4 + 3] = static_cast<uint8_t>(u >> 24);
        }
        h.update(le, sizeof le);
    }
    h.final(hash_);
    // string_index_ is only needed while adding nodes; release it and trim buffers once built.
    std::unordered_map<std::string, uint32_t>().swap(string_index_);
    nodes.shrink_to_fit();
    strings.shrink_to_fit();
    return true;
}

bool TypeTree::parse_blob(ByteReader& r, uint32_t format, const std::unordered_map<uint32_t, std::string>* common,
                          TypeTree& out) {
    out = TypeTree();
    int32_t node_count = r.i32();
    int32_t string_size = r.i32();
    const size_t node_size = format >= 19 ? 32 : 24;
    if (!r.ok() || node_count <= 0 || string_size < 0) return false;
    if (static_cast<uint64_t>(node_count) * node_size + static_cast<uint64_t>(string_size) > r.remaining()) {
        r.fail();
        return false;
    }
    const size_t nodes_at = r.pos();
    const uint8_t* strbuf = r.data() + nodes_at + static_cast<size_t>(node_count) * node_size;
    auto str = [&](uint32_t v, std::string& s) {
        if (v & 0x80000000u) {
            uint32_t off = v & 0x7FFFFFFFu;
            if (common) {
                auto it = common->find(off);
                if (it != common->end()) { s = it->second; return; }
            }
            s = "?" + std::to_string(off);
            return;
        }
        if (v >= static_cast<uint32_t>(string_size)) { s = "?"; return; }
        const char* p = reinterpret_cast<const char*>(strbuf + v);
        size_t max = static_cast<size_t>(string_size) - v;
        size_t len = strnlen(p, max);
        s.assign(p, len);
    };
    std::string t, n;
    out.nodes.reserve(static_cast<size_t>(node_count));
    for (int32_t i = 0; i < node_count; ++i) {
        int16_t version = r.i16();
        uint8_t level = r.u8();
        uint8_t type_flags = r.u8();
        uint32_t type_off = r.u32();
        uint32_t name_off = r.u32();
        int32_t byte_size = r.i32();
        r.i32();  // index
        uint32_t meta = r.u32();
        if (format >= 19) r.u64();  // ref type hash
        str(type_off, t);
        str(name_off, n);
        out.add_node(level, t.c_str(), n.c_str(), byte_size, meta, version, type_flags);
    }
    r.skip(static_cast<size_t>(string_size));
    return r.ok() && out.finish();
}

// ---- MD4 ----

namespace {
inline uint32_t rotl(uint32_t x, int s) { return (x << s) | (x >> (32 - s)); }
}  // namespace

Md4::Md4() : s_{0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u} {}

void Md4::block(const uint8_t* p) {
    uint32_t x[16];
    for (int i = 0; i < 16; ++i)
        x[i] = static_cast<uint32_t>(p[i * 4]) | static_cast<uint32_t>(p[i * 4 + 1]) << 8 |
               static_cast<uint32_t>(p[i * 4 + 2]) << 16 | static_cast<uint32_t>(p[i * 4 + 3]) << 24;
    uint32_t a = s_[0], b = s_[1], c = s_[2], d = s_[3];
    auto F = [](uint32_t x, uint32_t y, uint32_t z) { return (x & y) | (~x & z); };
    auto G = [](uint32_t x, uint32_t y, uint32_t z) { return (x & y) | (x & z) | (y & z); };
    auto H = [](uint32_t x, uint32_t y, uint32_t z) { return x ^ y ^ z; };
    static const int r1[4] = {3, 7, 11, 19}, r2[4] = {3, 5, 9, 13}, r3[4] = {3, 9, 11, 15};
    for (int i = 0; i < 16; ++i) {
        uint32_t t = a + F(b, c, d) + x[i];
        a = d; d = c; c = b; b = rotl(t, r1[i % 4]);
    }
    for (int i = 0; i < 16; ++i) {
        int k = (i % 4) * 4 + i / 4;
        uint32_t t = a + G(b, c, d) + x[k] + 0x5a827999u;
        a = d; d = c; c = b; b = rotl(t, r2[i % 4]);
    }
    static const int order3[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
    for (int i = 0; i < 16; ++i) {
        uint32_t t = a + H(b, c, d) + x[order3[i]] + 0x6ed9eba1u;
        a = d; d = c; c = b; b = rotl(t, r3[i % 4]);
    }
    s_[0] += a; s_[1] += b; s_[2] += c; s_[3] += d;
}

void Md4::update(const void* data, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    len_ += len;
    while (len) {
        size_t n = 64 - buf_len_;
        if (n > len) n = len;
        std::memcpy(buf_ + buf_len_, p, n);
        buf_len_ += n;
        p += n;
        len -= n;
        if (buf_len_ == 64) {
            block(buf_);
            buf_len_ = 0;
        }
    }
}

void Md4::final(uint8_t out[16]) {
    uint64_t bits = len_ * 8;
    uint8_t pad = 0x80;
    update(&pad, 1);
    uint8_t zero = 0;
    while (buf_len_ != 56) update(&zero, 1);
    uint8_t le[8];
    for (int i = 0; i < 8; ++i) le[i] = static_cast<uint8_t>(bits >> (8 * i));
    update(le, 8);
    for (int i = 0; i < 4; ++i)
        for (int k = 0; k < 4; ++k) out[i * 4 + k] = static_cast<uint8_t>(s_[i] >> (8 * k));
}

void md4(const void* data, size_t len, uint8_t out[16]) {
    Md4 h;
    h.update(data, len);
    h.final(out);
}

}  // namespace radical::serialize
