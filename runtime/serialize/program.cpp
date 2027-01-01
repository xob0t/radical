#include "serialize/program.h"

#include <cstring>

#include "core/log.h"
#include "serialize/value.h"

namespace radical::serialize {

namespace {

bool is_byte_prim(Prim p) { return p == Prim::SInt8 || p == Prim::UInt8 || p == Prim::Char; }

const char* kind_name(FieldKind k) {
    static const char* names[] = {"bool", "i8",     "u8",    "i16",     "u16",     "i32",  "u32",    "i64",
                                  "u64",  "f32",    "f64",   "string",  "bytes",   "blob", "rawspan", "struct",
                                  "array"};
    return names[static_cast<int>(k)];
}

const char* op_name(OpCode c) {
    static const char* names[] = {"scalar", "string", "bytes", "blobref", "rawspan", "array",
                                  "skip", "skipstring", "skipvector", "skipnode", "align"};
    return names[static_cast<int>(c)];
}

}  // namespace

struct Compiler {
    const TypeTree& t;
    Program& p;
    const char* context;

    struct Bound {
        uint32_t node;
        const Field* field;
    };

    // The node a dotted path names under base, or kNoNode. Only plain classes are descended.
    uint32_t resolve_path(uint32_t base, const char* path, size_t len) const {
        if (len == 0) return base;
        uint32_t node = base;
        size_t start = 0;
        while (start <= len) {
            size_t end = start;
            while (end < len && path[end] != '.') ++end;
            std::string seg(path + start, end - start);
            const TypeNode& n = t.nodes[node];
            if (n.prim != Prim::None || n.is_vector) return kNoNode;
            node = t.find_child(node, seg.c_str());
            if (node == kNoNode) return kNoNode;
            start = end + 1;
            if (end == len) break;
        }
        return node;
    }

    bool bytes_like(uint32_t c) const {
        const TypeNode& n = t.nodes[c];
        if (n.prim == Prim::String || n.prim == Prim::TypelessData) return true;
        if (!n.is_vector) return false;
        uint32_t e = t.vector_element(c);
        return e != kNoNode && is_byte_prim(t.nodes[e].prim);
    }

    bool compatible(uint32_t c, const Field& f) const {
        const TypeNode& n = t.nodes[c];
        switch (f.kind) {
        case FieldKind::String: return n.prim == Prim::String;
        case FieldKind::Bytes:
        case FieldKind::BlobRef: return bytes_like(c);
        case FieldKind::RawSpan: return true;
        case FieldKind::Struct: return f.sub && n.prim == Prim::None && !n.is_vector;
        case FieldKind::Array: return f.array && n.is_vector && t.vector_element(c) != kNoNode;
        default: return prim_is_scalar(n.prim);
        }
    }

    // First alternative of a '|' list that exists under base with a compatible type; else the
    // first that exists (reported as a mismatch); else kNoNode.
    uint32_t resolve(uint32_t base, const Field& f) const {
        const char* p0 = f.path;
        uint32_t first = kNoNode;
        for (;;) {
            const char* bar = std::strchr(p0, '|');
            size_t len = bar ? static_cast<size_t>(bar - p0) : std::strlen(p0);
            uint32_t n = resolve_path(base, p0, len);
            if (n != kNoNode && compatible(n, f)) return n;
            if (n != kNoNode && first == kNoNode) first = n;
            if (!bar) return f.optional ? kNoNode : first;
            p0 = bar + 1;
        }
    }

    std::vector<Op>& block(uint32_t b) { return p.blocks_[b]; }

    void push(uint32_t b, const Op& op) { block(b).push_back(op); }

    void set_align_last(uint32_t b) {
        std::vector<Op>& ops = block(b);
        if (!ops.empty()) ops.back().align = true;
        else {
            Op a;
            a.code = OpCode::Align;
            ops.push_back(a);
        }
    }

    // Fixed byte size of a node with no alignment inside it, or -1.
    int64_t fixed_size(uint32_t i) const {
        const TypeNode& n = t.nodes[i];
        if (prim_is_scalar(n.prim)) return prim_size(n.prim);
        if (n.prim != Prim::None || n.is_vector) return -1;
        int64_t s = 0;
        for (uint32_t c = t.first_child(i); c != kNoNode; c = t.next_sibling(i, c)) {
            int64_t cs = fixed_size(c);
            if (cs < 0 || t.nodes[c].aligned()) return -1;
            s += cs;
        }
        return s;
    }

    void emit_skip(uint32_t b, uint32_t c) {
        const TypeNode& n = t.nodes[c];
        int64_t fixed = fixed_size(c);
        Op op;
        if (fixed >= 0) {
            std::vector<Op>& ops = block(b);
            if (!ops.empty() && !(b == 0 && ops.size() == p.bound_root_ops_) &&
                ops.back().code == OpCode::SkipFixed && !ops.back().align) {
                ops.back().arg += static_cast<uint32_t>(fixed);
                ops.back().align = n.aligned();
                return;
            }
            op.code = OpCode::SkipFixed;
            op.arg = static_cast<uint32_t>(fixed);
            op.align = n.aligned();
        } else if (n.prim == Prim::String || n.prim == Prim::TypelessData) {
            op.code = OpCode::SkipString;
            op.align = n.prim == Prim::String || n.aligned();
        } else if (n.is_vector) {
            uint32_t e = t.vector_element(c);
            int64_t es = e == kNoNode ? -1 : fixed_size(e);
            if (es >= 0 && (!t.nodes[e].aligned() || es % 4 == 0)) {
                op.code = OpCode::SkipVector;
                op.arg = static_cast<uint32_t>(es);
                op.align = n.aligned() || t.vector_aligned(c);
            } else {
                op.code = OpCode::SkipNode;
                op.arg = c;
            }
        } else {
            op.code = OpCode::SkipNode;
            op.arg = c;
        }
        push(b, op);
    }

    void mismatch(uint32_t c, const Field& f) {
        if (!context) return;
        RWARN("serialize", "%s: field '%s' is %s in the type tree, bound as %s; skipped", context, f.path, t.type(c),
              kind_name(f.kind));
    }

    void emit_field(uint32_t b, uint32_t c, const Field& f, uint32_t base) {
        const TypeNode& n = t.nodes[c];
        Op op;
        op.offset = base + f.offset;
        if (!compatible(c, f)) { mismatch(c, f); emit_skip(b, c); return; }
        switch (f.kind) {
        case FieldKind::String:
            op.code = OpCode::String;
            op.align = true;
            push(b, op);
            return;
        case FieldKind::Bytes:
        case FieldKind::BlobRef:
            op.code = f.kind == FieldKind::Bytes ? OpCode::Bytes : OpCode::BlobRef;
            op.align = n.aligned() || n.prim == Prim::String || (n.is_vector && t.vector_aligned(c));
            push(b, op);
            return;
        case FieldKind::RawSpan:
            op.code = OpCode::RawSpan;
            op.arg = c;
            op.align = false;  // skip_node handles node alignment
            push(b, op);
            return;
        case FieldKind::Struct:
            compile_struct(b, c, *f.sub, base + f.offset);
            if (n.aligned()) set_align_last(b);
            return;
        case FieldKind::Array: {
            uint32_t e = t.vector_element(c);
            uint32_t sub = static_cast<uint32_t>(p.blocks_.size());
            p.blocks_.emplace_back();
            compile_element(sub, e, *f.array->elem);
            op.code = OpCode::Array;
            op.arg = sub;
            op.array = f.array;
            op.align = n.aligned() || t.vector_aligned(c);
            push(b, op);
            return;
        }
        default:
            op.code = OpCode::Scalar;
            op.src = n.prim;
            op.dst = f.kind;
            op.align = n.aligned();
            push(b, op);
            return;
        }
    }

    void compile_element(uint32_t b, uint32_t e, const FieldTable& table) {
        for (uint32_t k = 0; k < table.count; ++k) {
            if (table.fields[k].path[0] == '\0') {  // the element itself
                emit_field(b, e, table.fields[k], 0);
                return;
            }
        }
        const TypeNode& n = t.nodes[e];
        if (n.prim != Prim::None || n.is_vector) {
            if (context) RWARN("serialize", "%s: array element %s is not a struct; skipped", context, t.type(e));
            emit_skip(b, e);
            return;
        }
        compile_struct(b, e, table, 0);
        if (n.aligned()) set_align_last(b);
    }

    // Compiles the children of node with the fields of table (paths relative to node).
    void compile_struct(uint32_t b, uint32_t node, const FieldTable& table, uint32_t base) {
        std::vector<Bound> bound;
        for (uint32_t k = 0; k < table.count; ++k) {
            const Field& f = table.fields[k];
            uint32_t n = resolve(node, f);
            if (n == kNoNode || n == node) {
                if (context && !f.optional)
                    RWARN("serialize", "%s: field '%s' of %s not in the type tree; using the default", context, f.path,
                      table.name);
                continue;
            }
            bound.push_back({n, &f});
        }
        compile_children(b, node, bound, base);
    }

    void compile_children(uint32_t b, uint32_t node, const std::vector<Bound>& bound, uint32_t base) {
        for (uint32_t c = t.first_child(node); c != kNoNode; c = t.next_sibling(node, c)) {
            const Field* hit = nullptr;
            bool inside = false;
            for (const Bound& bd : bound) {
                if (bd.node == c) hit = bd.field;
                else if (bd.node > c && bd.node < t.nodes[c].end) inside = true;
            }
            if (hit) {
                emit_field(b, c, *hit, base);
                if (b == 0 && node == 0) p.bound_root_ops_ = p.blocks_[0].size();
            } else if (inside) {
                compile_children(b, c, bound, base);
                if (t.nodes[c].aligned()) set_align_last(b);
                if (b == 0 && node == 0) p.bound_root_ops_ = p.blocks_[0].size();
            } else {
                emit_skip(b, c);
            }
        }
    }
};

std::unique_ptr<Program> Program::compile(const TypeTree& tree, const FieldTable& table, const char* context) {
    std::unique_ptr<Program> p(new Program());
    p->tree_ = &tree;
    p->blocks_.emplace_back();
    if (tree.nodes.empty()) return p;
    Compiler c{tree, *p, context};
    c.compile_struct(0, 0, table, 0);
    if (tree.nodes[0].aligned()) {
        if (p->blocks_[0].size() == p->bound_root_ops_) {
            Op a;
            a.code = OpCode::Align;
            p->blocks_[0].push_back(a);
        } else {
            c.set_align_last(0);
        }
    }
    auto is_skip_op = [](OpCode code) {
        return code == OpCode::SkipFixed || code == OpCode::SkipString || code == OpCode::SkipVector ||
               code == OpCode::SkipNode || code == OpCode::Align;
    };
    size_t active = p->blocks_[0].size();
    while (active > 0 && is_skip_op(p->blocks_[0][active - 1].code)) --active;
    p->active_root_ops_ = active;
    return p;
}

size_t Program::op_count() const {
    size_t n = 0;
    for (const auto& b : blocks_) n += b.size();
    return n;
}

std::string Program::describe() const {
    std::string s;
    char buf[160];
    for (size_t b = 0; b < blocks_.size(); ++b) {
        std::snprintf(buf, sizeof buf, "block %llu:\n", static_cast<unsigned long long>(b));
        s += buf;
        for (const Op& op : blocks_[b]) {
            switch (op.code) {
            case OpCode::Scalar:
                std::snprintf(buf, sizeof buf, "  %-10s %s -> %s @%u", op_name(op.code), prim_name(op.src),
                              kind_name(op.dst), op.offset);
                break;
            case OpCode::SkipFixed:
            case OpCode::SkipVector:
                std::snprintf(buf, sizeof buf, "  %-10s %u", op_name(op.code), op.arg);
                break;
            case OpCode::SkipNode:
                std::snprintf(buf, sizeof buf, "  %-10s %s %s", op_name(op.code), tree_->type(op.arg), tree_->name(op.arg));
                break;
            case OpCode::Array:
                std::snprintf(buf, sizeof buf, "  %-10s @%u block %u", op_name(op.code), op.offset, op.arg);
                break;
            case OpCode::Align:
            case OpCode::SkipString:
                std::snprintf(buf, sizeof buf, "  %-10s", op_name(op.code));
                break;
            default:
                std::snprintf(buf, sizeof buf, "  %-10s @%u", op_name(op.code), op.offset);
                break;
            }
            s += buf;
            if (op.align) s += " +align";
            s += "\n";
        }
    }
    return s;
}

namespace {

template <class T>
void put(uint8_t* p, T v) {
    std::memcpy(p, &v, sizeof v);
}

void store(uint8_t* p, FieldKind k, int64_t i, uint64_t u, double f, int src_class) {
    // src_class: 0 signed int, 1 unsigned int, 2 float
    auto as_i = [&]() -> int64_t { return src_class == 0 ? i : src_class == 1 ? static_cast<int64_t>(u) : static_cast<int64_t>(f); };
    auto as_u = [&]() -> uint64_t { return src_class == 1 ? u : src_class == 0 ? static_cast<uint64_t>(i) : static_cast<uint64_t>(f); };
    auto as_f = [&]() -> double { return src_class == 2 ? f : src_class == 0 ? static_cast<double>(i) : static_cast<double>(u); };
    switch (k) {
    case FieldKind::Bool: put<bool>(p, src_class == 2 ? f != 0.0 : as_u() != 0); break;
    case FieldKind::I8: put<int8_t>(p, static_cast<int8_t>(as_i())); break;
    case FieldKind::U8: put<uint8_t>(p, static_cast<uint8_t>(as_u())); break;
    case FieldKind::I16: put<int16_t>(p, static_cast<int16_t>(as_i())); break;
    case FieldKind::U16: put<uint16_t>(p, static_cast<uint16_t>(as_u())); break;
    case FieldKind::I32: put<int32_t>(p, static_cast<int32_t>(as_i())); break;
    case FieldKind::U32: put<uint32_t>(p, static_cast<uint32_t>(as_u())); break;
    case FieldKind::I64: put<int64_t>(p, as_i()); break;
    case FieldKind::U64: put<uint64_t>(p, as_u()); break;
    case FieldKind::F32: put<float>(p, static_cast<float>(as_f())); break;
    case FieldKind::F64: put<double>(p, as_f()); break;
    default: break;
    }
}

}  // namespace

bool Program::run(ByteReader& r, void* dst, uint64_t object_offset) const {
    return run_block(0, blocks_[0].size(), r, static_cast<uint8_t*>(dst), object_offset);
}

bool Program::run_fields(ByteReader& r, void* dst, uint64_t object_offset) const {
    return run_block(0, active_root_ops_, r, static_cast<uint8_t*>(dst), object_offset);
}

bool Program::run_bound_fields(ByteReader& r, void* dst, uint64_t object_offset) const {
    return run_block(0, bound_root_ops_, r, static_cast<uint8_t*>(dst), object_offset);
}

bool Program::run_block(uint32_t block, size_t limit, ByteReader& r, uint8_t* dst, uint64_t object_offset) const {
    const std::vector<Op>& ops = blocks_[block];
    for (size_t oi = 0; oi < limit; ++oi) {
        const Op& op = ops[oi];
        switch (op.code) {
        case OpCode::Scalar: {
            int64_t i = 0;
            uint64_t u = 0;
            double f = 0;
            int cls = 0;
            switch (op.src) {
            case Prim::Bool:
            case Prim::UInt8:
            case Prim::Char: u = r.u8(); cls = 1; break;
            case Prim::SInt8: i = r.i8(); break;
            case Prim::SInt16: i = r.i16(); break;
            case Prim::UInt16: u = r.u16(); cls = 1; break;
            case Prim::SInt32: i = r.i32(); break;
            case Prim::UInt32: u = r.u32(); cls = 1; break;
            case Prim::SInt64: i = r.i64(); break;
            case Prim::UInt64: u = r.u64(); cls = 1; break;
            case Prim::Float: f = r.f32(); cls = 2; break;
            case Prim::Double: f = r.f64(); cls = 2; break;
            default: return false;
            }
            if (!r.ok()) return false;
            store(dst + op.offset, op.dst, i, u, f, cls);
            break;
        }
        case OpCode::String: {
            std::string& s = *reinterpret_cast<std::string*>(dst + op.offset);
            if (!r.aligned_string(s)) return false;
            break;
        }
        case OpCode::Bytes: {
            std::vector<uint8_t>& v = *reinterpret_cast<std::vector<uint8_t>*>(dst + op.offset);
            int32_t n = r.i32();
            if (!r.ok() || n < 0 || static_cast<size_t>(n) > r.remaining()) return false;
            v.resize(static_cast<size_t>(n));
            if (n > 0 && !r.bytes(v.data(), static_cast<size_t>(n))) {
                v.clear();
                return false;
            }
            break;
        }
        case OpCode::BlobRef: {
            BlobRef& b = *reinterpret_cast<BlobRef*>(dst + op.offset);
            int32_t n = r.i32();
            if (!r.ok() || n < 0 || static_cast<size_t>(n) > r.remaining()) return false;
            b.file_offset = object_offset + r.pos();
            b.size = static_cast<uint32_t>(n);
            r.skip(static_cast<size_t>(n));
            break;
        }
        case OpCode::RawSpan: {
            BlobRef& b = *reinterpret_cast<BlobRef*>(dst + op.offset);
            const size_t start = r.pos();
            if (!skip_node(*tree_, op.arg, r)) return false;
            b.file_offset = object_offset + start;
            b.size = static_cast<uint32_t>(r.pos() - start);
            break;
        }
        case OpCode::Array: {
            int32_t n = r.i32();
            if (!r.ok() || n < 0 || static_cast<size_t>(n) > r.remaining() + 1024) return false;
            void* vec = dst + op.offset;
            op.array->resize(vec, static_cast<size_t>(n));
            for (int32_t k = 0; k < n; ++k)
                if (!run_block(op.arg, blocks_[op.arg].size(), r,
                               static_cast<uint8_t*>(op.array->at(vec, static_cast<size_t>(k))), object_offset))
                    return false;
            break;
        }
        case OpCode::SkipFixed: r.skip(op.arg); break;
        case OpCode::SkipString: {
            int32_t n = r.i32();
            if (n < 0) return false;
            r.skip(static_cast<size_t>(n));
            break;
        }
        case OpCode::SkipVector: {
            int32_t n = r.i32();
            if (n < 0) return false;
            uint64_t bytes = static_cast<uint64_t>(n) * op.arg;
            if (bytes > r.remaining()) return false;
            r.skip(static_cast<size_t>(bytes));
            break;
        }
        case OpCode::SkipNode:
            if (!skip_node(*tree_, op.arg, r)) return false;
            break;
        case OpCode::Align: break;
        }
        if (op.align || op.code == OpCode::Align) r.align(4);
        if (!r.ok()) return false;
    }
    return true;
}

}  // namespace radical::serialize
