#include "serialize/value.h"

#include <cinttypes>
#include <cmath>
#include <cstring>

#include "serialize/serialized_file.h"

namespace radical::serialize {

namespace {

bool is_byte_prim(Prim p) { return p == Prim::SInt8 || p == Prim::UInt8 || p == Prim::Char; }

struct Walker {
    const TypeTree& t;
    ByteReader& r;
    const WalkOptions& opt;
    std::string error;
    std::vector<std::string> path;  // filled while unwinding after an error
    bool in_registry = false;

    bool fail(const std::string& msg) {
        if (error.empty()) error = msg;
        return false;
    }

    bool scalar(Prim p, Value& v) {
        switch (p) {
        case Prim::Bool: v.kind = Value::Kind::Bool; v.b = r.boolean(); break;
        case Prim::SInt8: v.kind = Value::Kind::Int; v.i = r.i8(); break;
        case Prim::UInt8:
        case Prim::Char: v.kind = Value::Kind::UInt; v.u = r.u8(); break;
        case Prim::SInt16: v.kind = Value::Kind::Int; v.i = r.i16(); break;
        case Prim::UInt16: v.kind = Value::Kind::UInt; v.u = r.u16(); break;
        case Prim::SInt32: v.kind = Value::Kind::Int; v.i = r.i32(); break;
        case Prim::UInt32: v.kind = Value::Kind::UInt; v.u = r.u32(); break;
        case Prim::SInt64: v.kind = Value::Kind::Int; v.i = r.i64(); break;
        case Prim::UInt64: v.kind = Value::Kind::UInt; v.u = r.u64(); break;
        case Prim::Float: v.kind = Value::Kind::Float; v.f = r.f32(); break;
        case Prim::Double: v.kind = Value::Kind::Float; v.f = r.f64(); break;
        default: return fail("not a scalar");
        }
        return r.ok() || fail("read past end of object");
    }

    bool length(int32_t& n, size_t min_elem) {
        n = r.i32();
        if (!r.ok()) return fail("read past end of object");
        if (n < 0) return fail("negative array length " + std::to_string(n));
        if (min_elem > 0 && static_cast<uint64_t>(n) * min_elem > r.remaining())
            return fail("array length " + std::to_string(n) + " exceeds remaining bytes");
        if (min_elem == 0 && n > (1 << 24)) return fail("implausible array length " + std::to_string(n));
        return true;
    }

    // Smallest number of bytes a node can occupy (for array length sanity checks).
    size_t min_size(uint32_t i) const {
        const TypeNode& n = t.nodes[i];
        if (prim_is_scalar(n.prim)) return static_cast<size_t>(prim_size(n.prim));
        if (n.prim == Prim::String || n.prim == Prim::TypelessData || n.is_vector) return 4;
        size_t s = 0;
        for (uint32_t c = t.first_child(i); c != kNoNode; c = t.next_sibling(i, c)) s += min_size(c);
        return s;
    }

    const SerializedType* find_ref_type(const Value& obj) {
        // ReferencedObject: { rid, type: { class, ns, asm }, data }
        if (!opt.ref_types) return nullptr;
        const Value* type = obj.field(t, "type");
        if (!type) return nullptr;
        const Value* cls = type->field(t, "class");
        const Value* ns = type->field(t, "ns");
        const Value* asmv = type->field(t, "asm");
        if (!cls || !ns || !asmv) return nullptr;
        for (const SerializedType& rt : *opt.ref_types)
            if (rt.class_name == cls->s && rt.name_space == ns->s && rt.assembly_name == asmv->s) return &rt;
        return nullptr;
    }

    bool read(uint32_t i, Value& v) {
        const TypeNode& n = t.nodes[i];
        v.node = i;
        bool align = n.aligned();
        bool ok = true;
        if (prim_is_scalar(n.prim)) {
            ok = scalar(n.prim, v);
        } else if (n.prim == Prim::String) {
            v.kind = Value::Kind::String;
            int32_t len;
            ok = length(len, 1);
            if (ok) {
                v.s.assign(reinterpret_cast<const char*>(r.cursor()), static_cast<size_t>(len));
                r.skip(static_cast<size_t>(len));
                align = true;  // strings always pad to 4 (their Array child is aligned)
            }
        } else if (n.prim == Prim::TypelessData) {
            v.kind = Value::Kind::Bytes;
            int32_t len;
            ok = length(len, 1);
            if (ok) {
                v.s.assign(reinterpret_cast<const char*>(r.cursor()), static_cast<size_t>(len));
                r.skip(static_cast<size_t>(len));
            }
        } else if (n.is_vector) {
            if (t.vector_aligned(i)) align = true;
            uint32_t elem = t.vector_element(i);
            if (elem == kNoNode) return fail("vector without element node");
            int32_t count;
            ok = length(count, min_size(elem));
            if (ok && is_byte_prim(t.nodes[elem].prim) && !t.nodes[elem].aligned()) {
                v.kind = Value::Kind::Bytes;
                v.s.assign(reinterpret_cast<const char*>(r.cursor()), static_cast<size_t>(count));
                r.skip(static_cast<size_t>(count));
            } else if (ok) {
                v.kind = Value::Kind::Array;
                v.items.resize(static_cast<size_t>(count));
                for (int32_t k = 0; k < count && ok; ++k) {
                    ok = read(elem, v.items[static_cast<size_t>(k)]);
                    if (!ok) path.push_back("[" + std::to_string(k) + "]");
                }
            }
        } else {
            v.kind = Value::Kind::Object;
            const bool was_in_registry = in_registry;
            for (uint32_t c = t.first_child(i); c != kNoNode && ok; c = t.next_sibling(i, c)) {
                if (std::strcmp(t.type(c), "ManagedReferencesRegistry") == 0) {
                    if (in_registry) continue;  // a nested registry is written only once, at the top
                    in_registry = true;
                }
                if (std::strcmp(t.type(c), "ReferencedObjectData") == 0) {
                    const SerializedType* rt = find_ref_type(v);
                    if (!rt) {
                        // An empty class name means a null reference with no data.
                        const Value* type = v.field(t, "type");
                        const Value* cls = type ? type->field(t, "class") : nullptr;
                        if (cls && cls->s.empty()) continue;
                        ok = fail("ReferencedObjectData without a matching ref type");
                        break;
                    }
                    if (!rt->tree) { ok = fail("ref type has no type tree"); break; }
                    // The referenced data uses its own tree; walk it with a nested walker.
                    Value data;
                    Walker sub{*rt->tree, r, opt, {}, {}, in_registry};
                    ok = sub.read(0, data);
                    if (!ok) { error = sub.error; break; }
                    // Keep the data as Bytes-free placeholder object: its nodes belong to another tree.
                    Value placeholder;
                    placeholder.node = c;
                    placeholder.kind = Value::Kind::Object;
                    v.items.push_back(std::move(placeholder));
                    continue;
                }
                v.items.emplace_back();
                ok = read(c, v.items.back());
                if (!ok) path.push_back(t.name(c));
            }
            in_registry = was_in_registry;
        }
        if (!ok) return false;
        if (align) r.align(4);
        return r.ok() || fail("read past end of object");
    }
};

void escape(std::string& out, const std::string& s) {
    out.push_back('"');
    for (unsigned char c : s) {
        if (c >= 0x20 && c < 0x7f && c != '\\' && c != '"') {
            out.push_back(static_cast<char>(c));
        } else {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\x%02x", c);
            out += buf;
        }
    }
    out.push_back('"');
}

void format_float(std::string& out, double f, bool is_double) {
    if (std::isnan(f)) { out += "nan"; return; }
    if (std::isinf(f)) { out += f < 0 ? "-inf" : "inf"; return; }
    char buf[64];
    std::snprintf(buf, sizeof buf, is_double ? "%.17g" : "%.9g", f);
    out += buf;
}

void format_scalar(std::string& out, const TypeTree& t, const Value& v) {
    char buf[32];
    switch (v.kind) {
    case Value::Kind::Bool: out += v.b ? "true" : "false"; break;
    case Value::Kind::Int: std::snprintf(buf, sizeof buf, "%" PRId64, v.i); out += buf; break;
    case Value::Kind::UInt: std::snprintf(buf, sizeof buf, "%" PRIu64, v.u); out += buf; break;
    case Value::Kind::Float: format_float(out, v.f, t.nodes[v.node].prim == Prim::Double); break;
    case Value::Kind::String: escape(out, v.s); break;
    case Value::Kind::Bytes:
        std::snprintf(buf, sizeof buf, "bytes:%zu:", v.s.size());
        out += buf;
        std::snprintf(buf, sizeof buf, "%08x", crc32(v.s.data(), v.s.size()));
        out += buf;
        break;
    default: break;
    }
}

void canon(const TypeTree& t, const Value& v, std::string& path, std::string& out) {
    switch (v.kind) {
    case Value::Kind::Empty: return;
    case Value::Kind::Object:
        for (const Value& f : v.items) {
            size_t len = path.size();
            if (!path.empty()) path.push_back('.');
            path += t.name(f.node);
            canon(t, f, path, out);
            path.resize(len);
        }
        return;
    case Value::Kind::Array: {
        out += path;
        out += "[]=";
        out += std::to_string(v.items.size());
        out.push_back('\n');
        for (size_t k = 0; k < v.items.size(); ++k) {
            size_t len = path.size();
            path += "[" + std::to_string(k) + "]";
            canon(t, v.items[k], path, out);
            path.resize(len);
        }
        return;
    }
    default:
        out += path;
        out.push_back('=');
        format_scalar(out, t, v);
        out.push_back('\n');
        return;
    }
}

}  // namespace

const Value* Value::field(const TypeTree& t, const char* name) const {
    if (kind != Kind::Object) return nullptr;
    for (const Value& f : items)
        if (f.node != kNoNode && std::strcmp(t.name(f.node), name) == 0) return &f;
    return nullptr;
}

WalkResult walk(const TypeTree& t, ByteReader& r, Value& out, const WalkOptions& opt) {
    WalkResult res;
    size_t start = r.pos();
    Walker w{t, r, opt, {}, {}, false};
    out = Value();
    res.ok = !t.nodes.empty() && w.read(0, out);
    res.consumed = r.pos() - start;
    if (!res.ok) {
        std::string p;
        for (size_t k = w.path.size(); k-- > 0;) {
            if (!p.empty() && w.path[k][0] != '[') p.push_back('.');
            p += w.path[k];
        }
        res.error = (w.error.empty() ? std::string("read error") : w.error) + " at " + (p.empty() ? "<root>" : p) +
                    " (offset " + std::to_string(r.pos() - start) + ")";
    }
    return res;
}

bool skip_node(const TypeTree& t, uint32_t node, ByteReader& r) {
    const TypeNode& n = t.nodes[node];
    bool align = n.aligned();
    if (prim_is_scalar(n.prim)) {
        r.skip(static_cast<size_t>(prim_size(n.prim)));
    } else if (n.prim == Prim::String || n.prim == Prim::TypelessData) {
        int32_t len = r.i32();
        if (len < 0) return false;
        r.skip(static_cast<size_t>(len));
        if (n.prim == Prim::String) align = true;
    } else if (n.is_vector) {
        if (t.vector_aligned(node)) align = true;
        uint32_t elem = t.vector_element(node);
        if (elem == kNoNode) return false;
        int32_t count = r.i32();
        if (count < 0 || !r.ok()) return false;
        const TypeNode& e = t.nodes[elem];
        if (prim_is_scalar(e.prim) && (!e.aligned() || prim_size(e.prim) % 4 == 0)) {
            uint64_t bytes = static_cast<uint64_t>(count) * static_cast<uint64_t>(prim_size(e.prim));
            if (bytes > r.remaining()) { r.fail(); return false; }
            r.skip(static_cast<size_t>(bytes));
        } else {
            for (int32_t k = 0; k < count; ++k)
                if (!skip_node(t, elem, r)) return false;
        }
    } else {
        for (uint32_t c = t.first_child(node); c != kNoNode; c = t.next_sibling(node, c)) {
            if (std::strcmp(t.type(c), "ReferencedObjectData") == 0) return false;  // needs ref types: walk instead
            if (!skip_node(t, c, r)) return false;
        }
    }
    if (align) r.align(4);
    return r.ok();
}

void print_value(std::FILE* out, const TypeTree& t, const Value& v, int indent, size_t max_items) {
    std::string line(static_cast<size_t>(indent) * 2, ' ');
    if (v.node != kNoNode) {
        line += t.name(v.node);
        line += " (";
        line += t.type(v.node);
        line += ")";
    }
    switch (v.kind) {
    case Value::Kind::Object:
        std::fprintf(out, "%s\n", line.c_str());
        for (const Value& f : v.items) print_value(out, t, f, indent + 1, max_items);
        return;
    case Value::Kind::Array:
        std::fprintf(out, "%s [%zu]\n", line.c_str(), v.items.size());
        for (size_t k = 0; k < v.items.size() && k < max_items; ++k) {
            const Value& e = v.items[k];
            if (e.kind == Value::Kind::Object) {
                std::fprintf(out, "%*s[%zu]\n", (indent + 1) * 2, "", k);
                for (const Value& f : e.items) print_value(out, t, f, indent + 2, max_items);
            } else {
                std::string s;
                format_scalar(s, t, e);
                std::fprintf(out, "%*s[%zu] = %s\n", (indent + 1) * 2, "", k, s.c_str());
            }
        }
        if (v.items.size() > max_items) std::fprintf(out, "%*s... %zu more\n", (indent + 1) * 2, "", v.items.size() - max_items);
        return;
    case Value::Kind::Bytes: {
        std::string hex;
        char buf[4];
        for (size_t k = 0; k < v.s.size() && k < 32; ++k) {
            std::snprintf(buf, sizeof buf, "%02x", static_cast<unsigned char>(v.s[k]));
            hex += buf;
        }
        std::fprintf(out, "%s = [%zu bytes] %s%s\n", line.c_str(), v.s.size(), hex.c_str(), v.s.size() > 32 ? "..." : "");
        return;
    }
    case Value::Kind::String: {
        std::string s;
        if (v.s.size() > 200) {
            escape(s, v.s.substr(0, 200));
            s += "... (" + std::to_string(v.s.size()) + " bytes)";
        } else {
            escape(s, v.s);
        }
        std::fprintf(out, "%s = %s\n", line.c_str(), s.c_str());
        return;
    }
    default: {
        std::string s;
        format_scalar(s, t, v);
        std::fprintf(out, "%s = %s\n", line.c_str(), s.c_str());
        return;
    }
    }
}

void canonical_lines(const TypeTree& t, const Value& root, std::string& out) {
    std::string path;
    canon(t, root, path, out);
}

uint32_t crc32(const void* data, size_t len, uint32_t crc) {
    static uint32_t table[256];
    static bool ready = false;
    if (!ready) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        ready = true;
    }
    const uint8_t* p = static_cast<const uint8_t*>(data);
    crc = ~crc;
    for (size_t i = 0; i < len; ++i) crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

uint64_t fnv1a64(const void* data, size_t len, uint64_t h) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

}  // namespace radical::serialize
