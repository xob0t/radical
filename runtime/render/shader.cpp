#include "render/shader.h"
#include "core/sha256.h"
#include "render/dxbc_scan.h"

#include <algorithm>
#include <cstring>
#include <set>
#include <strings.h>

#include "core/log.h"
#include "core/object.h"
#include "core/platform.h"
#include "render/material.h"
#include "render/program_source.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "serialize/bundle.h"
#include "serialize/value.h"

namespace radical::render {

void normalize_vector_param(CBParam& cp) {
    if (cp.matrix) return;
    cp.rows = std::max(cp.rows, cp.columns);
    cp.columns = 1;
}

void param_shape(const CBParam& cp, int& registers, int& width) {
    if (!cp.matrix) {
        registers = 1;
        width = std::clamp(cp.rows, 1, 4);
        return;
    }
    const int rows = cp.rows > 0 ? std::min(cp.rows, 4) : 4, columns = cp.columns > 0 ? std::min(cp.columns, 4) : 4;
    registers = cp.row_major ? rows : columns;
    width = cp.row_major ? columns : rows;
}

int param_bytes(const CBParam& cp) {
    int registers, width;
    param_shape(cp, registers, width);
    return (std::max(1, cp.array_size) * registers - 1) * 16 + width * 4;
}

void pack_param(const CBParam& cp, const float* src, size_t elements, uint8_t* dst, size_t room) {
    int registers, width;
    param_shape(cp, registers, width);
    const bool integer = cp.type == 1 || cp.type == 2 || cp.type == 5;
    const size_t per = cp.matrix ? 16 : 4;
    for (size_t e = 0; e < elements; e++)
        for (int k = 0; k < registers; k++)
            for (int j = 0; j < width; j++) {
                const size_t at = ((e * size_t(registers) + size_t(k)) * 4 + size_t(j)) * 4;
                if (at + 4 > room) return;
                // A register holds a column (column_major: its components are rows) or a row (row_major).
                const float f = !cp.matrix ? src[e * per + size_t(j)]
                                : cp.row_major ? src[e * per + size_t(j) * 4 + size_t(k)]
                                               : src[e * per + size_t(k) * 4 + size_t(j)];
                if (integer) {
                    const int32_t i = int32_t(f);
                    std::memcpy(dst + at, &i, 4);
                } else {
                    std::memcpy(dst + at, &f, 4);
                }
            }
}

namespace {

using serialize::TypeTree;
using serialize::Value;

// A cursor into a walker value tree.
struct V {
    const TypeTree* t = nullptr;
    const Value* v = nullptr;
    explicit operator bool() const { return v != nullptr; }
    V operator[](const char* name) const {
        if (!v || v->kind != Value::Kind::Object) return {t, nullptr};
        return {t, v->field(*t, name)};
    }
    size_t size() const { return v && v->kind == Value::Kind::Array ? v->items.size() : 0; }
    V at(size_t i) const { return i < size() ? V{t, &v->items[i]} : V{t, nullptr}; }
    int64_t i(int64_t def = 0) const {
        if (!v) return def;
        switch (v->kind) {
            case Value::Kind::Int: return v->i;
            case Value::Kind::UInt: return int64_t(v->u);
            case Value::Kind::Float: return int64_t(v->f);
            case Value::Kind::Bool: return v->b;
            default: return def;
        }
    }
    double f(double def = 0) const {
        if (!v) return def;
        switch (v->kind) {
            case Value::Kind::Int: return double(v->i);
            case Value::Kind::UInt: return double(v->u);
            case Value::Kind::Float: return v->f;
            case Value::Kind::Bool: return v->b;
            default: return def;
        }
    }
    std::string s() const {
        return v && (v->kind == Value::Kind::String || v->kind == Value::Kind::Bytes) ? v->s : std::string();
    }
};

// Little-endian reader over a decompressed blob entry.
struct Reader {
    const uint8_t* p;
    size_t n;
    size_t pos = 0;
    bool ok = true;
    int32_t i32() {
        if (pos + 4 > n) {
            ok = false;
            return 0;
        }
        int32_t v;
        std::memcpy(&v, p + pos, 4);
        pos += 4;
        return v;
    }
    std::string str() {
        int32_t len = i32();
        if (len < 0 || pos + size_t(len) > n) {
            ok = false;
            return std::string();
        }
        std::string s(reinterpret_cast<const char*>(p + pos), size_t(len));
        pos += size_t(len);
        align();
        return s;
    }
    void align() { pos = (pos + 3) & ~size_t(3); }
};

std::map<std::string, std::string> read_tags(V tags_map) {
    std::map<std::string, std::string> out;
    V tags = tags_map["tags"];
    for (size_t i = 0; i < tags.size(); i++) out[tags.at(i)["first"].s()] = tags.at(i)["second"].s();
    return out;
}

StateValue state_value(V sv) {
    StateValue out;
    out.value = float(sv["val"].f());
    std::string name = sv["name"].s();
    if (!name.empty() && name != "<noninit>") out.prop = property_id(name);
    return out;
}

int parse_queue(const std::string& q) {
    std::string base = q, rest;
    size_t sign = q.find_first_of("+-");
    if (sign != std::string::npos) {
        base = q.substr(0, sign);
        rest = q.substr(sign);
    }
    while (!base.empty() && base.back() == ' ') base.pop_back();
    std::string lower;
    for (char c : base) lower += char(std::tolower((unsigned char)c));
    int v = 2000;
    if (lower == "background") v = 1000;
    else if (lower == "geometry") v = 2000;
    else if (lower == "alphatest") v = 2450;
    else if (lower == "transparent") v = 3000;
    else if (lower == "overlay") v = 4000;
    else if (!lower.empty() && std::isdigit((unsigned char)lower[0])) return std::atoi(lower.c_str());
    if (!rest.empty()) v += std::atoi(rest.c_str());
    return v;
}

const std::string* find_tag(const std::map<std::string, std::string>& tags, const char* key) {
    for (auto& p : tags)
        if (strcasecmp(p.first.c_str(), key) == 0) return &p.second;
    return nullptr;
}

bool is_d3d11_type(int type, gfx::Stage stage) {
    // ShaderGpuProgramType: DX11VertexSM40 15, DX11VertexSM50 16, DX11PixelSM40 17, DX11PixelSM50 18.
    return stage == gfx::Stage::Vertex ? (type == 15 || type == 16) : (type == 17 || type == 18);
}

}  // namespace

struct ShaderBlob {
    struct CompressedSeg {
        std::vector<uint8_t> data;
        uint32_t decompressed_len = 0;
    };
    struct Entry {
        int32_t offset, length, segment;
    };
    // Only the D3D11 platform's LZ4-compressed segments are kept (typically 4-8x smaller than decompressed);
    // at most one decompressed segment is cached during scene-load warm-up and released before the next shader.
    std::vector<CompressedSeg> compressed;
    std::vector<Entry> entries;
    mutable int cached_seg = -1;
    mutable std::vector<uint8_t> cached_data;

    bool decompress_segment(size_t seg, std::vector<uint8_t>& out) const {
        if (seg >= compressed.size()) return false;
        const CompressedSeg& cs = compressed[seg];
        out.resize(cs.decompressed_len);
        long got = serialize::lz4_decompress(cs.data.data(), cs.data.size(), out.data(), cs.decompressed_len);
        return got == long(cs.decompressed_len);
    }

    int entry_segment(size_t i) const {
        if (i >= entries.size()) return -1;
        const int32_t s = entries[i].segment;
        return (s >= 0 && size_t(s) < compressed.size()) ? int(s) : -1;
    }

    bool slice_from_segment(size_t i, const std::vector<uint8_t>& seg_buf, const uint8_t*& p, size_t& n) const {
        if (i >= entries.size()) return false;
        const Entry& e = entries[i];
        if (e.offset < 0 || e.length < 0 || size_t(e.offset) + size_t(e.length) > seg_buf.size()) return false;
        p = seg_buf.data() + e.offset;
        n = size_t(e.length);
        return true;
    }

    bool entry(size_t i, bool keep_cache, std::vector<uint8_t>& scratch, const uint8_t*& p, size_t& n,
               int& seg_out, const std::vector<uint8_t>*& buf_out) const {
        seg_out = entry_segment(i);
        buf_out = nullptr;
        if (seg_out < 0) return false;
        const size_t s = size_t(seg_out);
        if (cached_seg == seg_out && !cached_data.empty()) {
            buf_out = &cached_data;
        } else if (keep_cache) {
            if (!decompress_segment(s, cached_data)) {
                release_cache();
                return false;
            }
            cached_seg = seg_out;
            buf_out = &cached_data;
        } else {
            if (!decompress_segment(s, scratch)) return false;
            buf_out = &scratch;
        }
        return slice_from_segment(i, *buf_out, p, n);
    }

    void release_cache() const {
        cached_seg = -1;
        std::vector<uint8_t>().swap(cached_data);
    }
};

struct StageCommonParams {
    std::vector<CBLayout> cbs;
    std::vector<std::pair<std::string, int>> cb_bindings;
    std::vector<TexBinding> textures;
    std::vector<InlineSampler> samplers;
};

namespace {

bool g_warmup_keep_blob_cache = false;
std::vector<std::shared_ptr<const ShaderBlob>>* g_warmup_blobs = nullptr;
size_t* g_warmup_materialized = nullptr;
size_t* g_warmup_peak_cache = nullptr;

bool read_blob(V root, int platform_index, ShaderBlob& out) {
    const std::string& compressed = root["compressedBlob"].v ? root["compressedBlob"].v->s : std::string();
    V offs = root["offsets"].at(size_t(platform_index));
    V clens = root["compressedLengths"].at(size_t(platform_index));
    V dlens = root["decompressedLengths"].at(size_t(platform_index));
    // Before 2019.3 these are flat arrays (one segment per platform).
    size_t segs = offs.size() ? offs.size() : 1;
    out.compressed.reserve(segs);
    for (size_t s = 0; s < segs; s++) {
        uint64_t off = uint64_t(offs.size() ? offs.at(s).i() : offs.i());
        uint64_t cl = uint64_t(clens.size() ? clens.at(s).i() : clens.i());
        uint64_t dl = uint64_t(dlens.size() ? dlens.at(s).i() : dlens.i());
        if (off + cl > compressed.size()) return false;
        ShaderBlob::CompressedSeg cs;
        cs.data.assign(reinterpret_cast<const uint8_t*>(compressed.data()) + off,
                       reinterpret_cast<const uint8_t*>(compressed.data()) + off + cl);
        cs.decompressed_len = uint32_t(dl);
        out.compressed.push_back(std::move(cs));
    }
    if (out.compressed.empty()) return false;
    // Decompress only segment 0 into a temporary buffer to read the entry table.
    std::vector<uint8_t> seg0;
    if (!out.decompress_segment(0, seg0)) return false;
    Reader r{seg0.data(), seg0.size()};
    int32_t count = r.i32();
    if (count < 0 || size_t(count) > seg0.size() / 12) return false;
    out.entries.reserve(size_t(count));
    for (int32_t i = 0; i < count && r.ok; i++) {
        ShaderBlob::Entry e;
        e.offset = r.i32();
        e.length = r.i32();
        e.segment = r.i32();
        out.entries.push_back(e);
    }
    return r.ok;
}

// The parameter entry of a variant (Unity 2021.2+): constant buffers and bindings.
void read_params(const uint8_t* p, size_t n, ProgramVariant& v) {
    Reader r{p, n};
    r.i32();  // blob version
    int32_t cb_count = r.i32();
    for (int32_t c = 0; c < cb_count && r.ok; c++) {
        CBLayout cb;
        cb.name = r.str();
        cb.size = r.i32();
        int32_t params = r.i32();
        for (int32_t k = 0; k < params && r.ok; k++) {
            CBParam cp;
            cp.name = r.str();
            cp.type = r.i32();
            cp.rows = r.i32();
            cp.columns = r.i32();
            cp.matrix = r.i32() > 0;
            cp.array_size = r.i32();
            cp.offset = r.i32();
            cp.prop = property_id(cp.name);
            normalize_vector_param(cp);
            cb.params.push_back(cp);
        }
        int32_t structs = r.i32();
        for (int32_t k = 0; k < structs && r.ok; k++) {
            std::string sname = r.str();
            r.i32();  // index
            r.i32();  // array size
            r.i32();  // struct size
            int32_t members = r.i32();
            for (int32_t m = 0; m < members && r.ok; m++) {
                CBParam cp;
                cp.name = sname + "." + r.str();
                cp.type = r.i32();
                cp.rows = r.i32();
                cp.columns = r.i32();
                cp.matrix = r.i32() > 0;
                cp.array_size = r.i32();
                cp.offset = r.i32();
                cp.prop = property_id(cp.name);
                normalize_vector_param(cp);
                cb.params.push_back(cp);
            }
        }
        cb.prop = property_id(cb.name);
        v.cbs.push_back(std::move(cb));
    }
    int32_t binds = r.i32();
    for (int32_t b = 0; b < binds && r.ok; b++) {
        std::string name = r.str();
        int32_t type = r.i32();
        if (type == 0) {
            TexBinding t;
            t.name = name;
            t.prop = property_id(name);
            t.slot = r.i32();
            t.sampler_slot = r.i32();
            uint32_t extra = uint32_t(r.i32());
            t.dim = int(extra >> 1);
            v.textures.push_back(t);
        } else if (type == 1) {
            int32_t slot = r.i32();
            r.i32();  // array size
            for (CBLayout& cb : v.cbs)
                if (cb.name == name) cb.slot = slot;
        } else if (type == 4) {
            InlineSampler s;
            s.slot = r.i32();
            s.flags = uint32_t(r.i32());
            v.samplers.push_back(s);
        } else {
            r.i32();
            r.i32();
        }
    }
    if (!r.ok) RWARN("shader", "parameter entry ends early");
}

// Parse stage-level m_CommonParameters once per stage rather than re-walking the Value tree per variant.
std::shared_ptr<StageCommonParams> parse_common(V common, const std::map<int, std::string>& names) {
    auto out = std::make_shared<StageCommonParams>();
    auto name_of = [&](V idx) {
        auto it = names.find(int(idx.i(-1)));
        return it == names.end() ? std::string() : it->second;
    };
    V cbs = common["m_ConstantBuffers"];
    for (size_t i = 0; i < cbs.size(); i++) {
        V c = cbs.at(i);
        std::string name = name_of(c["m_NameIndex"]);
        CBLayout* target = nullptr;
        for (CBLayout& cb : out->cbs)
            if (cb.name == name) target = &cb;
        if (!target) {
            out->cbs.emplace_back();
            target = &out->cbs.back();
            target->name = name;
            target->prop = property_id(name);
        }
        target->size = std::max(target->size, int(c["m_Size"].i()));
        V mats = c["m_MatrixParams"];
        for (size_t k = 0; k < mats.size(); k++) {
            CBParam p;
            p.name = name_of(mats.at(k)["m_NameIndex"]);
            p.prop = property_id(p.name);
            p.offset = int(mats.at(k)["m_Index"].i());
            p.array_size = int(mats.at(k)["m_ArraySize"].i());
            p.type = int(mats.at(k)["m_Type"].i());
            p.rows = p.columns = int(mats.at(k)["m_RowCount"].i(4));
            p.matrix = true;
            target->params.push_back(p);
        }
        V vecs = c["m_VectorParams"];
        for (size_t k = 0; k < vecs.size(); k++) {
            CBParam p;
            p.name = name_of(vecs.at(k)["m_NameIndex"]);
            p.prop = property_id(p.name);
            p.offset = int(vecs.at(k)["m_Index"].i());
            p.array_size = int(vecs.at(k)["m_ArraySize"].i());
            p.type = int(vecs.at(k)["m_Type"].i());
            p.rows = int(vecs.at(k)["m_Dim"].i(4));
            target->params.push_back(p);
        }
    }
    V binds = common["m_ConstantBufferBindings"];
    for (size_t i = 0; i < binds.size(); i++) {
        out->cb_bindings.push_back({name_of(binds.at(i)["m_NameIndex"]), int(binds.at(i)["m_Index"].i())});
    }
    V texs = common["m_TextureParams"];
    for (size_t i = 0; i < texs.size(); i++) {
        TexBinding t;
        t.name = name_of(texs.at(i)["m_NameIndex"]);
        t.prop = property_id(t.name);
        t.slot = int(texs.at(i)["m_Index"].i());
        t.sampler_slot = int(texs.at(i)["m_SamplerIndex"].i(-1));
        t.dim = int(texs.at(i)["m_Dim"].i(2));
        out->textures.push_back(t);
    }
    V samplers = common["m_Samplers"];
    for (size_t i = 0; i < samplers.size(); i++) {
        InlineSampler s;
        s.flags = uint32_t(samplers.at(i)["sampler"].i());
        s.slot = int(samplers.at(i)["bindPoint"].i());
        out->samplers.push_back(s);
    }
    return out;
}

void merge_common_params(const StageCommonParams& common, ProgramVariant& v) {
    for (const CBLayout& c : common.cbs) {
        CBLayout* target = nullptr;
        for (CBLayout& cb : v.cbs)
            if (cb.name == c.name) target = &cb;
        if (!target) {
            v.cbs.emplace_back();
            target = &v.cbs.back();
            target->name = c.name;
            target->prop = c.prop;
        }
        target->size = std::max(target->size, c.size);
        target->params.insert(target->params.end(), c.params.begin(), c.params.end());
    }
    for (const auto& b : common.cb_bindings) {
        for (CBLayout& cb : v.cbs)
            if (cb.name == b.first) cb.slot = b.second;
    }
    v.textures.insert(v.textures.end(), common.textures.begin(), common.textures.end());
    v.samplers.insert(v.samplers.end(), common.samplers.begin(), common.samplers.end());
}

// A matrix's packing from the program's own reflection data: Unity's parameter data gives its rows and columns but
// not whether HLSL packed it row_major or column_major, and the two put different bytes in each register.
void apply_matrix_packing(const uint8_t* dxbc, size_t size, ProgramVariant& v) {
    bool any = false;
    for (const CBLayout& cb : v.cbs)
        for (const CBParam& cp : cb.params) any |= cp.matrix;
    std::vector<DxbcConstant> ks;
    if (!any || !dxbc_constants(dxbc, size, ks)) return;
    for (CBLayout& cb : v.cbs)
        for (CBParam& cp : cb.params) {
            if (!cp.matrix) continue;
            for (const DxbcConstant& k : ks)
                if ((k.cls == 2 || k.cls == 3) && int(k.offset) == cp.offset && k.name == cp.name && k.buffer == cb.name) {
                    cp.row_major = k.cls == 2;
                    cp.rows = k.rows;
                    cp.columns = k.columns;
                }
        }
}

// The names behind a variant's slots, for backends that bind by name (gfx::ProgramLayout).
gfx::ProgramLayout layout_of(const ProgramVariant& v) {
    gfx::ProgramLayout l;
    for (const CBLayout& cb : v.cbs) {
        if (cb.slot < 0) continue;
        for (const CBParam& cp : cb.params) {
            l.constants.push_back({cp.name, cb.slot, cp.offset, std::min(param_bytes(cp), std::max(0, cb.size - cp.offset))});
        }
    }
    for (const TexBinding& t : v.textures) l.textures.push_back({t.name, t.slot, t.sampler_slot});
    return l;
}

void read_stage(V prog, gfx::Stage stage, const std::shared_ptr<const ShaderBlob>& blob,
                const std::map<int, std::string>& names, const std::string& shader, int pass, const char* what,
                const std::vector<std::string>& keyword_names, StageProgram& out) {
    V tiers = prog["m_PlayerSubPrograms"];
    V param_tiers = prog["m_ParameterBlobIndices"];
    std::shared_ptr<StageCommonParams> common = parse_common(prog["m_CommonParameters"], names);
    std::set<std::vector<uint16_t>> seen_keywords;
    for (size_t t = 0; t < tiers.size(); t++) {
        V list = tiers.at(t);
        V params = param_tiers.at(t);
        for (size_t i = 0; i < list.size(); i++) {
            V sp = list.at(i);
            int type = int(sp["m_GpuProgramType"].i());
            if (!is_d3d11_type(type, stage)) continue;
            ProgramVariant pv;
            pv.gpu_program_type = type;
            V kw = sp["m_KeywordIndices"];
            pv.keywords.reserve(kw.size());
            for (size_t k = 0; k < kw.size(); k++) pv.keywords.push_back(uint16_t(kw.at(k).i()));
            std::sort(pv.keywords.begin(), pv.keywords.end());
            // The same keyword set can appear once per tier; keep the first.
            if (!seen_keywords.insert(pv.keywords).second) continue;
            const int32_t blob_idx = int32_t(sp["m_BlobIndex"].i());
            if (blob_idx < 0 || size_t(blob_idx) >= blob->entries.size()) {
                RWARN("shader", "%s: subprogram blob entry %d missing", what, blob_idx);
                continue;
            }
            auto def = std::make_shared<ProgramVariant::Deferred>();
            def->blob = blob;
            def->common = common;
            def->blob_index = blob_idx;
            def->param_blob_index = params.size() > i ? int32_t(params.at(i).i()) : -1;
            def->stage = stage;
            def->shader = shader;
            def->pass = pass;
            def->keyword_names.reserve(pv.keywords.size());
            for (uint16_t k : pv.keywords)
                if (k < keyword_names.size()) def->keyword_names.push_back(keyword_names[k]);
            pv.deferred = std::move(def);
            pv.materialized = false;
            out.variants.push_back(std::move(pv));
        }
    }
}

bool pass_warmed_up(const ShaderPass& p) {
    if (p.type != 0) return false;
    for (const auto& t : p.tags)
        if (strcasecmp(t.first.c_str(), "LightMode") == 0) {
            const std::string& m = t.second;
            return strcasecmp(m.c_str(), "Always") == 0 || strcasecmp(m.c_str(), "ForwardBase") == 0 ||
                   strcasecmp(m.c_str(), "SRPDefaultUnlit") == 0;
        }
    return true;
}

}  // namespace

// Main-thread only (device program creation and ProgramVariant::materialized are main-thread only).
void ensure_variant_ready(const ProgramVariant& cv) {
    if (cv.materialized) return;
    auto& pv = const_cast<ProgramVariant&>(cv);
    std::shared_ptr<const ProgramVariant::Deferred> def = pv.deferred;
    if (!def || !def->blob) {
        pv.materialized = true;
        return;
    }
    const bool keep_cache = g_warmup_keep_blob_cache;
    if (keep_cache && g_warmup_blobs) g_warmup_blobs->push_back(def->blob);
    std::vector<uint8_t> prog_scratch;
    const uint8_t* p = nullptr;
    size_t n = 0;
    int prog_seg = -1;
    const std::vector<uint8_t>* prog_buf = nullptr;
    bool ok = false;
    if (!def->blob->entry(size_t(def->blob_index), keep_cache, prog_scratch, p, n, prog_seg, prog_buf)) {
        RWARN("shader", "%s pass %d: subprogram blob entry %d out of range or failed to decompress",
              def->shader.c_str(), def->pass, def->blob_index);
    } else {
        if (keep_cache && g_warmup_peak_cache)
            *g_warmup_peak_cache = std::max(*g_warmup_peak_cache, def->blob->cached_data.capacity());
        // Entry: version, program type, 4 stats, temp registers, keywords, then the code.
        Reader r{p, n};
        for (int k = 0; k < 6; k++) r.i32();
        int32_t kws = r.i32();
        for (int32_t k = 0; k < kws && r.ok; k++) r.str();
        int32_t code_size = r.i32();
        if (!r.ok || code_size <= 0 || r.pos + size_t(code_size) > n) {
            RWARN("shader", "%s pass %d: bad subprogram entry %d", def->shader.c_str(), def->pass, def->blob_index);
        } else {
            const uint8_t* code = p + r.pos;
            const uint8_t* dxbc = nullptr;
            for (int32_t k = 0; k + 4 <= code_size && k < 128; k++)
                if (std::memcmp(code + k, "DXBC", 4) == 0) {
                    dxbc = code + k;
                    break;
                }
            if (!dxbc || dxbc + 28 > code + code_size) {
                RWARN("shader", "%s pass %d: no DXBC in subprogram entry %d", def->shader.c_str(), def->pass,
                      def->blob_index);
            } else {
                uint32_t dxbc_size = 0;
                std::memcpy(&dxbc_size, dxbc + 24, 4);
                if (dxbc + dxbc_size > code + code_size) dxbc_size = uint32_t(code + code_size - dxbc);
                if (def->param_blob_index >= 0) {
                    const uint8_t* pp = nullptr;
                    size_t pn = 0;
                    const int param_seg = def->blob->entry_segment(size_t(def->param_blob_index));
                    if (param_seg >= 0 && param_seg == prog_seg && prog_buf) {
                        // Reuse the already-decompressed segment buffer without invalidating dxbc.
                        if (def->blob->slice_from_segment(size_t(def->param_blob_index), *prog_buf, pp, pn))
                            read_params(pp, pn, pv);
                        else
                            RWARN("shader", "%s pass %d: parameter blob entry %d out of range",
                                  def->shader.c_str(), def->pass, def->param_blob_index);
                    } else {
                        // Different segment: decompress into a local scratch so dxbc (pointing into prog_buf) stays valid.
                        std::vector<uint8_t> param_scratch;
                        int dummy_seg = -1;
                        const std::vector<uint8_t>* dummy_buf = nullptr;
                        if (def->blob->entry(size_t(def->param_blob_index), false, param_scratch, pp, pn, dummy_seg,
                                             dummy_buf))
                            read_params(pp, pn, pv);
                        else
                            RWARN("shader", "%s pass %d: parameter blob entry %d out of range or failed to decompress",
                                  def->shader.c_str(), def->pass, def->param_blob_index);
                    }
                }
                if (def->common) merge_common_params(*def->common, pv);
                apply_matrix_packing(dxbc, dxbc_size, pv);
                sha256(dxbc, dxbc_size, pv.sha256);
                ProgramKey key{def->shader, def->pass, def->stage, def->keyword_names};
                const gfx::ProgramLayout layout = layout_of(pv);
                pv.cg = find_cg_program(key);
                pv.has_cg = pv.cg != nullptr;
                if (pv.cg) cg_program_digest(*pv.cg, key, layout, pv.cg_sha256);
                if (gfx::Device* dev = render::device()) pv.program = make_program(dev, key, dxbc, dxbc_size, layout);
                pv.key = std::move(key);
                pv.layout = layout;
                if (def->stage == gfx::Stage::Vertex && pv.program) {
                    static const int32_t o2w = property_id("unity_ObjectToWorld");
                    int pos_reg = dxbc_input_register(dxbc, dxbc_size, "POSITION", 0);
                    for (const CBLayout& cb : pv.cbs)
                        for (const CBParam& cp : cb.params)
                            if (cp.prop == o2w && cp.matrix && !cp.row_major && cp.columns == 4 && cp.offset % 16 == 0 &&
                                pos_reg >= 0 && cb.slot >= 0)
                                pv.canonical_object_transform =
                                    canonical_object_transform(dxbc, dxbc_size, pos_reg, cb.slot, cp.offset / 16);
                }
                ok = true;
            }
        }
    }
    if (ok && g_warmup_materialized) (*g_warmup_materialized)++;
    pv.deferred.reset();
    pv.materialized = true;
}

void warmup_scene_shaders() {
    if (!render::device()) return;
    const double t0 = platform::now();
    // Group live materials by shader so each shader's single-segment decompressed cache is released
    // immediately before moving on to the next shader (keeps Vita warm-up peak memory minimal).
    std::vector<Material*> grouped;
    const auto& mats = objects_of_class_raw(ClassID::Material);
    grouped.reserve(mats.size());
    for (Object* o : mats) {
        auto* m = static_cast<Material*>(o);
        if (!m || m->is_destroyed() || !m->shader || m->shader->is_destroyed() || !m->shader->data) continue;
        if (!m->shader->data->active()) continue;
        grouped.push_back(m);
    }
    std::stable_sort(grouped.begin(), grouped.end(), [](const Material* a, const Material* b) {
        return a->shader->data.get() < b->shader->data.get();
    });

    std::vector<std::shared_ptr<const ShaderBlob>> touched;
    size_t materialized = 0;
    size_t peak_cache = 0;
    g_warmup_keep_blob_cache = true;
    g_warmup_blobs = &touched;
    g_warmup_materialized = &materialized;
    g_warmup_peak_cache = &peak_cache;
    const ShaderData* prev_sd = nullptr;
    for (Material* m : grouped) {
        const ShaderData* sd = m->shader->data.get();
        if (sd != prev_sd) {
            for (const auto& b : touched)
                if (b) b->release_cache();
            touched.clear();
            prev_sd = sd;
        }
        const SubShader* sub = sd->active();
        if (!sub) continue;
        for (const ShaderPass& pass : sub->passes) {
            if (!pass_warmed_up(pass)) continue;
            const ProgramVariant* vs = select_variant(*sd, pass.vs, m->keywords);
            const ProgramVariant* ps = select_variant(*sd, pass.ps, m->keywords);
            if (vs && ps) pair_programs(*vs, *ps);
        }
    }
    g_warmup_keep_blob_cache = false;
    g_warmup_blobs = nullptr;
    g_warmup_materialized = nullptr;
    g_warmup_peak_cache = nullptr;
    for (const auto& b : touched)
        if (b) b->release_cache();
    if (materialized > 0)
        RLOG("shader", "warmup: %zu material(s), materialized %zu variant(s) in %.1f ms (peak cache %.2f MiB)",
             grouped.size(), materialized, (platform::now() - t0) * 1000.0, double(peak_cache) / (1024.0 * 1024.0));
}

const ShaderProperty* ShaderData::property(int32_t prop) const {
    for (const ShaderProperty& p : properties)
        if (p.prop == prop) return &p;
    return nullptr;
}

const SubShader* ShaderData::active() const {
    for (const SubShader& s : subshaders)
        for (const ShaderPass& p : s.passes)
            if (!p.vs.empty() && !p.ps.empty()) return &s;
    return nullptr;
}

std::shared_ptr<ShaderData> load_shader(serialize::AssetDatabase& db, serialize::ObjectHandle h) {
    Value value;
    serialize::WalkResult wr = db.walk(h, value);
    if (!wr.ok) {
        RWARN("shader", "%s path id %lld: %s", h.file->name().c_str(), (long long)h.info->path_id, wr.error.c_str());
        return std::make_shared<ShaderData>();
    }
    const TypeTree* tree = h.file->layout(*h.info).tree;
    if (!tree) return std::make_shared<ShaderData>();
    return load_shader_value(*tree, value);
}

std::shared_ptr<ShaderData> load_shader_value(const serialize::TypeTree& tree, const serialize::Value& value) {
    auto data = std::make_shared<ShaderData>();
    V root{&tree, &value};
    V pf = root["m_ParsedForm"];
    data->name = pf["m_Name"].s();
    data->fallback = pf["m_FallbackName"].s();
    V props = pf["m_PropInfo"]["m_Props"];
    for (size_t i = 0; i < props.size(); i++) {
        V p = props.at(i);
        ShaderProperty sp;
        sp.name = p["m_Name"].s();
        sp.prop = property_id(sp.name);
        sp.type = int(p["m_Type"].i());
        sp.flags = uint32_t(p["m_Flags"].i());
        const char* dv[4] = {"m_DefValue[0]", "m_DefValue[1]", "m_DefValue[2]", "m_DefValue[3]"};
        for (int k = 0; k < 4; k++) sp.def[k] = float(p[dv[k]].f());
        sp.default_texture = p["m_DefTexture"]["m_DefaultName"].s();
        sp.tex_dim = int(p["m_DefTexture"]["m_TexDim"].i(2));
        data->properties.push_back(sp);
    }
    V kws = pf["m_KeywordNames"];
    for (size_t i = 0; i < kws.size(); i++) data->keyword_names.push_back(kws.at(i).s());
    V kwflags = pf["m_KeywordFlags"];
    if (kwflags.v && kwflags.v->kind == Value::Kind::Bytes) {
        data->keyword_flags.reserve(kwflags.v->s.size());
        for (unsigned char c : kwflags.v->s) data->keyword_flags.push_back(uint8_t(c));
    } else {
        for (size_t i = 0; i < kwflags.size(); i++) data->keyword_flags.push_back(uint8_t(kwflags.at(i).i()));
    }

    int platform_index = -1;
    V platforms = root["platforms"];
    for (size_t i = 0; i < platforms.size(); i++)
        if (platforms.at(i).i() == 4) platform_index = int(i);  // ShaderCompilerPlatform D3D11
    auto blob = std::make_shared<ShaderBlob>();
    if (platform_index < 0) {
        RWARN("shader", "%s: no D3D11 programs", data->name.c_str());
    } else if (!read_blob(root, platform_index, *blob)) {
        RWARN("shader", "%s: D3D11 blob does not decompress", data->name.c_str());
        platform_index = -1;
    }

    V subs = pf["m_SubShaders"];
    for (size_t s = 0; s < subs.size(); s++) {
        V ss = subs.at(s);
        SubShader sub;
        sub.tags = read_tags(ss["m_Tags"]);
        sub.lod = int(ss["m_LOD"].i());
        V passes = ss["m_Passes"];
        for (size_t pi = 0; pi < passes.size(); pi++) {
            V p = passes.at(pi);
            ShaderPass pass;
            pass.type = int(p["m_Type"].i());
            pass.use_name = p["m_UseName"].s();
            if (pass.type == 2) pass.grab_name = p["m_TextureName"].s();
            V st = p["m_State"];
            pass.name = st["m_Name"].s();
            pass.tags = read_tags(st["m_Tags"]);
            V b = st["rtBlend0"];
            pass.state.src = state_value(b["srcBlend"]);
            pass.state.dst = state_value(b["destBlend"]);
            pass.state.src_alpha = state_value(b["srcBlendAlpha"]);
            pass.state.dst_alpha = state_value(b["destBlendAlpha"]);
            pass.state.op = state_value(b["blendOp"]);
            pass.state.op_alpha = state_value(b["blendOpAlpha"]);
            pass.state.col_mask = state_value(b["colMask"]);
            pass.state.ztest = state_value(st["zTest"]);
            pass.state.zwrite = state_value(st["zWrite"]);
            pass.state.cull = state_value(st["culling"]);
            pass.state.zclip = state_value(st["zClip"]);
            pass.state.offset_factor = state_value(st["offsetFactor"]);
            pass.state.offset_units = state_value(st["offsetUnits"]);
            auto read_stencil_op = [&](V so) -> StencilOpState {
                StencilOpState out;
                if (!so) return out;
                out.pass = state_value(so["pass"]);
                out.fail = state_value(so["fail"]);
                out.zfail = state_value(so["zFail"]);
                out.comp = state_value(so["comp"]);
                return out;
            };
            pass.state.stencil_op = read_stencil_op(st["stencilOp"]);
            pass.state.stencil_op_front = read_stencil_op(st["stencilOpFront"]);
            pass.state.stencil_op_back = read_stencil_op(st["stencilOpBack"]);
            if (st["stencilRef"]) pass.state.stencil_ref = state_value(st["stencilRef"]);
            if (st["stencilReadMask"]) pass.state.stencil_read_mask = state_value(st["stencilReadMask"]);
            if (st["stencilWriteMask"]) pass.state.stencil_write_mask = state_value(st["stencilWriteMask"]);
            auto sv_active = [](const StateValue& sv) { return sv.prop >= 0 || sv.value != 0.0f; };
            auto so_active = [&](const StencilOpState& so) {
                return sv_active(so.comp) || sv_active(so.pass) || sv_active(so.fail) || sv_active(so.zfail);
            };
            pass.state.has_stencil = so_active(pass.state.stencil_op) || so_active(pass.state.stencil_op_front) ||
                                     so_active(pass.state.stencil_op_back) || sv_active(pass.state.stencil_ref);
            std::map<int, std::string> names;
            V ni = p["m_NameIndices"];
            for (size_t k = 0; k < ni.size(); k++) names[int(ni.at(k)["second"].i())] = ni.at(k)["first"].s();
            if (platform_index >= 0 && pass.type == 0) {
                std::string what = data->name + " pass " + std::to_string(pi);
                read_stage(p["progVertex"], gfx::Stage::Vertex, blob, names, data->name, int(pi), what.c_str(),
                           data->keyword_names, pass.vs);
                read_stage(p["progFragment"], gfx::Stage::Fragment, blob, names, data->name, int(pi), what.c_str(),
                           data->keyword_names, pass.ps);
            }
            sub.passes.push_back(std::move(pass));
        }
        data->subshaders.push_back(std::move(sub));
    }
    if (const SubShader* a = data->active()) {
        const std::string* q = find_tag(a->tags, "Queue");
        if (!q && !a->passes.empty()) q = find_tag(a->passes[0].tags, "Queue");
        if (q) data->render_queue = parse_queue(*q);
        data->ok = true;
    }
    size_t variants = 0, passes = 0;
    for (const SubShader& s : data->subshaders)
        for (const ShaderPass& p : s.passes) {
            passes++;
            variants += p.vs.variants.size() + p.ps.variants.size();
        }
    RLOG("shader", "loaded %s: %zu subshader(s), %zu pass(es), %zu D3D11 program(s) (lazy), queue %d%s",
         data->name.c_str(), data->subshaders.size(), passes, variants, data->render_queue,
         data->ok ? "" : " (nothing drawable)");
    return data;
}

namespace {

// A variant's stage of `program`, made once and kept with the variant.
const ProgramVariant::CgAlternate& cg_alternate(const ProgramVariant& v, const CgProgram* program) {
    auto it = v.cg_alternates.find(program);
    if (it != v.cg_alternates.end()) return it->second;
    ProgramVariant::CgAlternate a;
    if (program) {
        a.has_cg = true;
        cg_program_digest(*program, v.key, v.layout, a.cg_sha256);
#ifdef __vita__
        a.program = make_cg_program(device(), *program, v.key, v.layout);
#else
        a.program = v.program;  // the device runs the game's DXBC; only the digest names the Cg program
#endif
    }
    return v.cg_alternates.emplace(program, std::move(a)).first->second;
}

}  // namespace

PairPrograms pair_programs(const ProgramVariant& vs, const ProgramVariant& ps) {
    ensure_variant_ready(vs);
    ensure_variant_ready(ps);
    PairPrograms out;
    const CgProgram* program = vs.cg;
    if (vs.cg != ps.cg || vs.key.keywords != ps.key.keywords) {  // pick_cg_pair_program, cached per pair
        auto cached = vs.cg_pairs.find(&ps);
        const bool first = cached == vs.cg_pairs.end();
        if (first)
            cached = vs.cg_pairs.emplace(&ps, pick_cg_pair_program(vs.cg, ps.cg, vs.key.shader, vs.key.pass,
                                                                    vs.key.keywords, ps.key.keywords)).first;
        program = cached->second;
        if (first && (program != vs.cg || program != ps.cg)) {
            std::string kw;
            for (const std::string& k : program ? program->keywords : std::vector<std::string>())
                kw += (kw.empty() ? "" : " ") + k;
            RLOG("shader", "%s pass %d: the vertex and fragment variants' keywords differ; both stages run the Cg program "
                 "for their keywords together (%s)", vs.key.shader.c_str(), vs.key.pass,
                 program ? (kw.empty() ? "for any keywords" : kw.c_str()) : "none");
        }
    }
    if (!program && vs.reported_no_cg.insert(&ps).second) {
        // What a game draws that no Cg program covers: on the Vita these draws are dropped, on PC the DXBC draws them.
        // Logged once per (vertex, fragment) variant pair on every target, so a PC run lists what a port's
        // cg-programs.txt still needs, fragment-only keywords included.
        std::string kw;
        for (const std::string& k : vs.key.keywords) kw += (kw.empty() ? "" : " ") + k;
        for (const std::string& k : ps.key.keywords)
            if (std::find(vs.key.keywords.begin(), vs.key.keywords.end(), k) == vs.key.keywords.end())
                kw += (kw.empty() ? "" : " ") + k;
        RLOG("shader", "drawn with no Cg program: %s pass %d (keywords: %s)%s", vs.key.shader.c_str(), vs.key.pass,
             kw.empty() ? "none" : kw.c_str(),
#ifdef __vita__
             ": not drawn"
#else
             ": the Vita draws nothing here"
#endif
        );
    }
    const ProgramVariant* stages[2] = {&vs, &ps};
    for (int s = 0; s < 2; s++) {
        const ProgramVariant& v = *stages[s];
        gfx::Program* prog = v.program.get();
        const uint8_t* digest = v.has_cg ? v.cg_sha256 : nullptr;
        if (v.cg != program) {
            const ProgramVariant::CgAlternate& a = cg_alternate(v, program);
            prog = a.program.get();
            digest = a.has_cg ? a.cg_sha256 : nullptr;
        }
        (s == 0 ? out.vs : out.ps) = prog;
        (s == 0 ? out.vs_cg : out.ps_cg) = digest;
    }
    return out;
}

// The variant for the enabled keywords (the material's and the global ones), as Unity picks it: the one with the most
// enabled keywords, then the fewest keywords that aren't enabled. A variant often has a keyword nothing enables: the
// first of a multi_compile set ("multi_compile DUMMY PIXELSNAP_ON"), which stands for "none of the set" and which no
// material lists. Among variants as close as each other, the one whose keywords that aren't enabled come earliest
// among the shader's keywords (a set's first, its default), then the first in the data.
const ProgramVariant* select_variant(const ShaderData& s, const StageProgram& p, const std::vector<std::string>& keywords) {
    if (p.variants.empty()) return nullptr;
    if (p.variants.size() == 1) {
        ensure_variant_ready(p.variants[0]);
        return &p.variants[0];
    }
    // The cache: one choice per set of material keywords, cleared when the global keywords change.
    VariantCache* cache = p.cache.get();
    const uint64_t generation = global_keywords_generation();
    if (keywords.empty() && cache && cache->empty_gen.load(std::memory_order_acquire) == generation) {
        const int idx = cache->empty_choice.load(std::memory_order_relaxed);
        if (idx >= -1) {
            if (idx < 0) return nullptr;
            const ProgramVariant& chosen = p.variants[size_t(idx)];
            ensure_variant_ready(chosen);
            return &chosen;
        }
    }
    thread_local std::string key;
    key.clear();
    for (const std::string& k : keywords) {
        key += k;
        key += '\n';
    }
    if (cache) {
        std::lock_guard<std::mutex> hold(cache->lock);
        if (cache->generation != generation) {
            cache->chosen.clear();
            cache->generation = generation;
            cache->empty_choice.store(-2, std::memory_order_relaxed);
            cache->empty_gen.store(~uint64_t(0), std::memory_order_release);
        }
        auto it = cache->chosen.find(key);
        if (it != cache->chosen.end()) {
            const int chosen_idx = it->second;
            if (keywords.empty()) {
                cache->empty_choice.store(chosen_idx, std::memory_order_relaxed);
                cache->empty_gen.store(generation, std::memory_order_release);
            }
            if (chosen_idx < 0) return nullptr;
            const ProgramVariant& chosen = p.variants[size_t(chosen_idx)];
            ensure_variant_ready(chosen);
            return &chosen;
        }
    }
    const std::vector<std::string>& globals = global_keywords();
    // Which of the shader's keywords are enabled, worked out once per call (variants are scored many times over).
    thread_local std::vector<uint8_t> enabled;
    enabled.assign(s.keyword_names.size(), 0);
    for (size_t k = 0; k < s.keyword_names.size(); k++) {
        const std::string& name = s.keyword_names[k];
        // A local keyword is enabled by the material alone; a global one by either.
        const bool local = k < s.keyword_flags.size() && (s.keyword_flags[k] & 1);
        enabled[k] = std::find(keywords.begin(), keywords.end(), name) != keywords.end() ||
                     (!local && std::find(globals.begin(), globals.end(), name) != globals.end());
    }
    const ProgramVariant* best = nullptr;
    size_t best_on = 0, best_off = 0, best_rank = 0;
    for (const ProgramVariant& v : p.variants) {
        size_t on = 0, off = 0, rank = 0;
        for (uint16_t k : v.keywords) {
            if (k < enabled.size() && enabled[k]) {
                on++;
            } else {
                off++;
                rank += k;
            }
        }
        if (!best || on > best_on || (on == best_on && (off < best_off || (off == best_off && rank < best_rank)))) {
            best = &v;
            best_on = on;
            best_off = off;
            best_rank = rank;
        }
    }
    if (cache) {
        std::lock_guard<std::mutex> hold(cache->lock);
        if (cache->generation == generation) {
            const int chosen_idx = best ? int(best - p.variants.data()) : -1;
            cache->chosen[key] = chosen_idx;
            if (keywords.empty()) {
                cache->empty_choice.store(chosen_idx, std::memory_order_relaxed);
                cache->empty_gen.store(generation, std::memory_order_release);
            }
        }
    }
    if (best) ensure_variant_ready(*best);
    return best;
}

}  // namespace radical::render
