// Mesh: channels and submeshes set from scripts, held as shared immutable blobs (objects.h),
// drawn from the shared geometry pool with one vertex stream per channel.
#include <algorithm>
#include <cfloat>
#include <cstddef>
#include <cmath>
#include <cstring>
#include <new>

#include "assets/asset_bundle.h"
#include "assets/assets.h"
#include "core/env_switch.h"
#include "core/log.h"
#include "core/unity_math.h"
#include "render/geometry_pool.h"
#include "render/mesh_decode.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/skinning.h"
#include "render/texture_pack.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"
#include "serialize/program.h"

namespace radical::render {

namespace {

// --- blobs -------------------------------------------------------------------------------------

uint32_t gpu_stride(const MeshBlob* b) { return mesh_gpu_stride(b); }

uint32_t hash_blob(uint8_t kind, gfx::AttribFormat format, uint8_t dim, const uint8_t* data, size_t size) {
    uint64_t h = 0x9E3779B97F4A7C15ull ^ (uint64_t(kind) << 16 | uint64_t(format) << 8 | dim) ^ (uint64_t(size) << 24);
    auto mix = [&](uint64_t w) {
        h = (h ^ w) * 0xff51afd7ed558ccdull;
        h ^= h >> 32;
    };
    size_t i = 0;
    for (; i + 8 <= size; i += 8) {
        uint64_t w;
        std::memcpy(&w, data + i, 8);
        mix(w);
    }
    if (i < size) {
        uint64_t w = 0;
        std::memcpy(&w, data + i, size - i);
        mix(w ^ 0x5bd1e995);
    }
    h *= 0xc4ceb9fe1a85ec53ull;
    return uint32_t(h ^ (h >> 29));
}

// The intern table: open addressing with linear probing, power-of-two size, at most 70% full.
struct BlobTable {
    std::vector<MeshBlob*> slots;
    size_t used = 0;

    size_t mask() const { return slots.size() - 1; }
    void grow() {
        std::vector<MeshBlob*> old;
        old.swap(slots);
        slots.assign(old.empty() ? 1024 : old.size() * 2, nullptr);
        for (MeshBlob* b : old)
            if (b) place(b);
    }
    void place(MeshBlob* b) {
        size_t i = b->hash & mask();
        while (slots[i]) i = (i + 1) & mask();
        slots[i] = b;
    }
    MeshBlob* find_or_add(uint8_t kind, gfx::AttribFormat format, uint8_t dim, const uint8_t* data, size_t size) {
        if ((used + 1) * 10 > slots.size() * 7) grow();
        uint32_t h = hash_blob(kind, format, dim, data, size);
        size_t i = h & mask();
        for (; slots[i]; i = (i + 1) & mask()) {
            MeshBlob* b = slots[i];
            if (b->hash == h && b->kind == kind && b->format == format && b->dim == dim && b->size == size &&
                (size == 0 || std::memcmp(b->data(), data, size) == 0))
                return b;
        }
        void* mem = ::operator new(sizeof(MeshBlob) + size);
        auto* b = new (mem) MeshBlob();
        b->size = uint32_t(size);
        b->hash = h;
        b->format = format;
        b->dim = dim;
        b->kind = kind;
        b->flags = MeshBlob::kInterned;
        if (size) std::memcpy(const_cast<uint8_t*>(b->data()), data, size);
        slots[i] = b;
        used++;
        return b;
    }
    void remove(MeshBlob* b) {
        size_t i = b->hash & mask();
        while (slots[i] != b) i = (i + 1) & mask();
        // Backward-shift deletion keeps every probe chain unbroken without tombstones.
        for (size_t j = (i + 1) & mask(); slots[j]; j = (j + 1) & mask()) {
            size_t home = slots[j]->hash & mask();
            // slots[j] may move to i if i lies cyclically in [home, j).
            if (((j - home) & mask()) >= ((j - i) & mask())) {
                slots[i] = slots[j];
                i = j;
            }
        }
        slots[i] = nullptr;
        used--;
    }
};

BlobTable& blob_table() {
    static BlobTable* t = new BlobTable();  // never destroyed: meshes may outlive static teardown
    return *t;
}

MeshBlob* make_blob(uint8_t kind, gfx::AttribFormat format, int dim, const void* data, size_t size) {
    MeshBlob* b = blob_table().find_or_add(kind, format, uint8_t(dim), static_cast<const uint8_t*>(data), size);
    b->refs++;
    return b;
}

// Private uninterned blob for runtime-mutated meshes (e.g. TextMeshPro / UGUI dynamic rebuilds):
// skips BlobTable hashing/probing/removal and enables zero-allocation in-place overwrites.
inline bool can_reuse_uninterned_blob(const MeshBlob* b) {
    return b && b->refs == 1 && !(b->flags & (MeshBlob::kInterned | MeshBlob::kUploaded | MeshBlob::kNoCpuData));
}

inline size_t grow_blob_capacity(size_t need, size_t cur_cap) {
    if (cur_cap == 0 || need <= cur_cap) return need;
    size_t grown = cur_cap + (cur_cap >> 1);
    if (grown < need) grown = need;
    return (grown + 15u) & ~size_t(15u);
}

MeshBlob* make_uninterned_blob(uint8_t kind, gfx::AttribFormat format, int dim, const void* data, size_t size,
                               size_t cap = 0) {
    const size_t alloc_cap = std::max(size, cap);
    void* mem = ::operator new(sizeof(MeshBlob) + alloc_cap);
    auto* b = new (mem) MeshBlob();
    b->size = uint32_t(size);
    b->capacity = uint32_t(alloc_cap);
    b->format = format;
    b->dim = uint8_t(dim);
    b->kind = kind;
    b->flags = 0;
    b->refs = 1;
    if (size && data) std::memcpy(const_cast<uint8_t*>(b->data()), data, size);
    else if (size) std::memset(const_cast<uint8_t*>(b->data()), 0, size);
    return b;
}

MeshBlob* make_uninterned_blob_resized(uint8_t kind, gfx::AttribFormat format, int dim, const void* src,
                                       size_t src_size, size_t new_size, size_t cap = 0) {
    const size_t alloc_cap = std::max(new_size, cap);
    void* mem = ::operator new(sizeof(MeshBlob) + alloc_cap);
    auto* b = new (mem) MeshBlob();
    b->size = uint32_t(new_size);
    b->capacity = uint32_t(alloc_cap);
    b->format = format;
    b->dim = uint8_t(dim);
    b->kind = kind;
    b->flags = 0;
    b->refs = 1;
    uint8_t* dst = const_cast<uint8_t*>(b->data());
    const size_t copy_n = std::min(src_size, new_size);
    if (copy_n && src) std::memcpy(dst, src, copy_n);
    if (new_size > copy_n) std::memset(dst + copy_n, 0, new_size - copy_n);
    return b;
}


size_t gpu_index_count(const MeshBlob* b) {
    size_t n = b->count();
    return b->topology() == 2 ? n / 4 * 6 : n;  // quads: two triangles each
}

size_t gpu_bytes(const MeshBlob* b) {
    if (b->kind == MeshBlob::Vertex) return size_t(b->count()) * gpu_stride(b);
    return gpu_index_count(b) * gfx::attrib_format_bytes(b->format);
}

gfx::BufferKind gpu_kind(const MeshBlob* b) {
    return b->kind == MeshBlob::Vertex ? gfx::BufferKind::Vertex : gfx::BufferKind::Index;
}

void unref(MeshBlob* b) {
    if (!b || --b->refs) return;
    if (b->flags & MeshBlob::kInterned) blob_table().remove(b);
    if (b->flags & MeshBlob::kUploaded) {
        geometry::Span s;
        s.page = b->gpu_page;
        s.offset = b->gpu_offset;
        s.gen = b->gpu_gen;
        geometry::release(gpu_kind(b), s, gpu_bytes(b));
    }
    b->~MeshBlob();
    ::operator delete(b);
}

// Writes src's data, as the device reads it, into target's own span. Vertex elements are padded
// to 4 bytes; quads become triangles.
bool upload_from(MeshBlob* target, const MeshBlob* src) {
    if ((target->flags & MeshBlob::kUploaded) && target->gpu_gen == uint16_t(geometry::pool_generation())) return true;
    if (src->flags & MeshBlob::kNoCpuData) return false;
    size_t bytes = gpu_bytes(src);
    if (!bytes) return false;
    const uint8_t* data = src->data();
    std::vector<uint8_t> staged;
    if (src->kind == MeshBlob::Vertex && gpu_stride(src) != src->element_bytes()) {
        size_t es = src->element_bytes(), st = gpu_stride(src);
        staged.assign(bytes, 0);
        for (uint32_t v = 0; v < src->count(); v++) std::memcpy(&staged[v * st], data + v * es, es);
        data = staged.data();
    } else if (src->kind != MeshBlob::Vertex && src->topology() == 2) {
        size_t is = gfx::attrib_format_bytes(src->format);
        staged.resize(bytes);
        size_t o = 0;
        for (size_t q = 0; q + 3 < src->count(); q += 4)
            for (size_t k : {0, 1, 2, 0, 2, 3}) {
                std::memcpy(&staged[o], data + (q + k) * is, is);
                o += is;
            }
        data = staged.data();
    }
    geometry::Span s;
    if (!geometry::alloc(gpu_kind(src), data, bytes, s)) return false;
    target->gpu_page = s.page;
    target->gpu_offset = s.offset;
    target->gpu_gen = s.gen;
    target->flags |= MeshBlob::kUploaded;
    return true;
}

bool upload(MeshBlob* b) { return upload_from(b, b); }

// A header-only blob of the mesh's own (no CPU payload).
MeshBlob* gpu_only_header(const MeshBlob* src) {
    void* mem = ::operator new(sizeof(MeshBlob));
    auto* b = new (mem) MeshBlob();
    b->refs = 1;
    b->size = src->size;
    b->format = src->format;
    b->dim = src->dim;
    b->kind = src->kind;
    b->flags = MeshBlob::kNoCpuData;
    return b;
}

// A header-only blob of the mesh's own, holding a device copy of src: what a mesh keeps of a
// channel once its CPU data is gone. Null if there's no device copy to be had.
MeshBlob* gpu_only_copy(const MeshBlob* src) {
    MeshBlob* b = gpu_only_header(src);
    if (src->size && !upload_from(b, src)) {
        unref(b);
        return nullptr;
    }
    return b;
}

uint32_t index_at(const MeshBlob* b, size_t i) {
    if (b->format == gfx::AttribFormat::UInt32) {
        uint32_t v;
        std::memcpy(&v, b->data() + i * 4, 4);
        return v;
    }
    uint16_t v;
    std::memcpy(&v, b->data() + i * 2, 2);
    return v;
}

// --- format conversion (GetAllocArrayFromChannel) ----------------------------------------------

// Mesh Float16 encoder preserves ties-away-from-zero rounding (unlike unity_math::float_to_half's round-to-even).
uint16_t float_to_half(float f) {
    uint32_t x;
    std::memcpy(&x, &f, 4);
    uint32_t sign = (x >> 16) & 0x8000;
    int exp = int((x >> 23) & 255) - 112;
    uint32_t man = x & 0x7fffff;
    if (((x >> 23) & 255) == 255) return uint16_t(sign | 0x7c00 | (man ? 0x200 : 0));
    if (exp <= 0) {
        if (exp < -10) return uint16_t(sign);
        man |= 0x800000;
        uint32_t shift = uint32_t(14 - exp);
        uint32_t r = man >> shift;
        if ((man >> (shift - 1)) & 1) r++;
        return uint16_t(sign | r);
    }
    if (exp >= 31) return uint16_t(sign | 0x7c00);
    uint32_t r = sign | (uint32_t(exp) << 10) | (man >> 13);
    if (man & 0x1000) r++;  // round half up (to nearest)
    return uint16_t(r);
}

float read_component(gfx::AttribFormat f, const uint8_t* p) {
    switch (f) {
        case gfx::AttribFormat::Float32: { float v; std::memcpy(&v, p, 4); return v; }
        case gfx::AttribFormat::Float16: { uint16_t v; std::memcpy(&v, p, 2); return unity_math::half_to_float(v); }
        case gfx::AttribFormat::UNorm8: return float(p[0]) / 255.0f;
        case gfx::AttribFormat::SNorm8: return std::max(float(int8_t(p[0])) / 127.0f, -1.0f);
        case gfx::AttribFormat::UNorm16: { uint16_t v; std::memcpy(&v, p, 2); return float(v) / 65535.0f; }
        case gfx::AttribFormat::SNorm16: { int16_t v; std::memcpy(&v, p, 2); return std::max(float(v) / 32767.0f, -1.0f); }
        case gfx::AttribFormat::UInt8: return float(p[0]);
        case gfx::AttribFormat::SInt8: return float(int8_t(p[0]));
        case gfx::AttribFormat::UInt16: { uint16_t v; std::memcpy(&v, p, 2); return float(v); }
        case gfx::AttribFormat::SInt16: { int16_t v; std::memcpy(&v, p, 2); return float(v); }
        case gfx::AttribFormat::UInt32: { uint32_t v; std::memcpy(&v, p, 4); return float(v); }
        case gfx::AttribFormat::SInt32: { int32_t v; std::memcpy(&v, p, 4); return float(v); }
    }
    return 0;
}

void write_component(gfx::AttribFormat f, float v, uint8_t* p) {
    auto norm = [&](float lo, float hi, float scale) { return std::lround(std::clamp(v, lo, hi) * scale); };
    switch (f) {
        case gfx::AttribFormat::Float32: std::memcpy(p, &v, 4); return;
        case gfx::AttribFormat::Float16: { uint16_t h = float_to_half(v); std::memcpy(p, &h, 2); return; }
        case gfx::AttribFormat::UNorm8: p[0] = uint8_t(norm(0, 1, 255)); return;
        case gfx::AttribFormat::SNorm8: p[0] = uint8_t(int8_t(norm(-1, 1, 127))); return;
        case gfx::AttribFormat::UNorm16: { uint16_t x = uint16_t(norm(0, 1, 65535)); std::memcpy(p, &x, 2); return; }
        case gfx::AttribFormat::SNorm16: { int16_t x = int16_t(norm(-1, 1, 32767)); std::memcpy(p, &x, 2); return; }
        case gfx::AttribFormat::UInt8: p[0] = uint8_t(v); return;
        case gfx::AttribFormat::SInt8: p[0] = uint8_t(int8_t(v)); return;
        case gfx::AttribFormat::UInt16: { uint16_t x = uint16_t(v); std::memcpy(p, &x, 2); return; }
        case gfx::AttribFormat::SInt16: { int16_t x = int16_t(v); std::memcpy(p, &x, 2); return; }
        case gfx::AttribFormat::UInt32: { uint32_t x = uint32_t(v); std::memcpy(p, &x, 4); return; }
        case gfx::AttribFormat::SInt32: { int32_t x = int32_t(v); std::memcpy(p, &x, 4); return; }
    }
}

// --- geometry helpers ----------------------------------------------------------------------------

gfx::Semantic channel_semantic(int ch, uint8_t& index) { return mesh_channel_semantic(ch, index); }

}  // namespace

uint32_t mesh_gpu_stride(const MeshBlob* b) { return uint32_t((b->element_bytes() + 3) & ~size_t(3)); }

void MeshBlob::read_floats(size_t vertex, float (&out)[4]) const {
    const size_t bytes = gfx::attrib_format_bytes(format);
    const uint8_t* p = data() + vertex * dim * bytes;
    const int n = std::min<int>(dim, 4);
    if (format == gfx::AttribFormat::Float32)
        std::memcpy(out, p, n * sizeof(float));
    else
        for (int i = 0; i < n; ++i) out[i] = read_component(format, p + i * bytes);
    for (int i = n; i < 4; ++i) out[i] = 0;
}

gfx::Semantic mesh_channel_semantic(int ch, uint8_t& index) {
    index = 0;
    switch (ch) {
        case 0: return gfx::Semantic::Position;
        case 1: return gfx::Semantic::Normal;
        case 2: return gfx::Semantic::Tangent;
        case 3: return gfx::Semantic::Color;
        case 12: return gfx::Semantic::BlendWeight;
        case 13: return gfx::Semantic::BlendIndices;
    }
    index = uint8_t(ch - 4);
    return gfx::Semantic::TexCoord;
}

namespace {

bool read_position(const MeshBlob* pos, int vertex_count, uint32_t i, Vector3& p) {
    if (!pos || (pos->flags & MeshBlob::kNoCpuData) || pos->format != gfx::AttribFormat::Float32 || pos->dim < 2 ||
        i >= uint32_t(vertex_count))
        return false;
    const float* f = reinterpret_cast<const float*>(pos->data() + size_t(i) * pos->element_bytes());
    p = {f[0], f[1], pos->dim > 2 ? f[2] : 0.0f};
    return true;
}

// Bounds of the vertices a submesh's indices reference (idx null: of every vertex).
void bounds_of(const MeshBlob* pos, int vertex_count, const MeshBlob* idx, int base, Vector3& center, Vector3& extents) {
    Vector3 lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    bool any = false;
    const bool fast_pos = pos && !(pos->flags & MeshBlob::kNoCpuData) && pos->format == gfx::AttribFormat::Float32 &&
                          pos->dim == 3 && vertex_count > 0;
    if (fast_pos) {
        const float* pf = reinterpret_cast<const float*>(pos->data());
        auto add_fast = [&](uint32_t i) {
            if (i >= uint32_t(vertex_count)) return;
            const float* f = pf + size_t(i) * 3;
            any = true;
            if (f[0] < lo.x) lo.x = f[0];
            if (f[1] < lo.y) lo.y = f[1];
            if (f[2] < lo.z) lo.z = f[2];
            if (f[0] > hi.x) hi.x = f[0];
            if (f[1] > hi.y) hi.y = f[1];
            if (f[2] > hi.z) hi.z = f[2];
        };
        if (idx) {
            if (!(idx->flags & MeshBlob::kNoCpuData)) {
                const uint32_t n = idx->count();
                if (idx->format == gfx::AttribFormat::UInt16 && base == 0) {
                    const uint16_t* p16 = reinterpret_cast<const uint16_t*>(idx->data());
                    for (uint32_t k = 0; k < n; k++) add_fast(p16[k]);
                } else {
                    for (uint32_t k = 0; k < n; k++) add_fast(uint32_t(int64_t(index_at(idx, k)) + base));
                }
            }
        } else {
            for (int i = 0; i < vertex_count; i++) add_fast(uint32_t(i));
        }
    } else {
        auto add = [&](uint32_t i) {
            Vector3 p;
            if (!read_position(pos, vertex_count, i, p)) return;
            any = true;
            lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
            hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
        };
        if (idx) {
            if (!(idx->flags & MeshBlob::kNoCpuData))
                for (uint32_t k = 0; k < idx->count(); k++) add(uint32_t(int64_t(index_at(idx, k)) + base));
        } else {
            for (int i = 0; i < vertex_count; i++) add(uint32_t(i));
        }
    }
    if (!any) {
        center = extents = {0, 0, 0};
        return;
    }
    center = {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
    extents = {(hi.x - lo.x) * 0.5f, (hi.y - lo.y) * 0.5f, (hi.z - lo.z) * 0.5f};
}

int popcount16(uint32_t v) { return __builtin_popcount(v & 0xffffu); }

constexpr int32_t kMaxSubMeshes = 0xffff;

inline bool checked_mul_size(size_t a, size_t b, size_t& out) { return !__builtin_mul_overflow(a, b, &out); }
inline bool checked_add_size(size_t a, size_t b, size_t& out) { return !__builtin_add_overflow(a, b, &out); }

}  // namespace

MeshBlobStats mesh_blob_stats() {
    MeshBlobStats s;
    const BlobTable& t = blob_table();
    s.heap.add(t.slots.capacity() * sizeof(MeshBlob*));
    for (const MeshBlob* b : t.slots) {
        if (!b) continue;
        s.blobs++;
        s.data_bytes += b->size;
        if (b->flags & MeshBlob::kUploaded) s.uploaded++;
        s.heap.add(sizeof(MeshBlob) + b->size);
    }
    return s;
}

// --- Mesh: storage -------------------------------------------------------------------------------

namespace {
uint64_t g_mesh_revisions = 0;
uint64_t g_mesh_physics3d_revisions = 0;
}

uint64_t Mesh::next_revision(bool physics3d, bool bump_cull) {
    if (physics3d) ++g_mesh_physics3d_revisions;
    if (bump_cull) bump_mesh_cull_epoch();
    return ++g_mesh_revisions;
}
uint64_t Mesh::physics3d_revision() { return g_mesh_physics3d_revisions; }

void Mesh::release_packed_ib() {
    if (!extra_) return;
    auto& pib = extra_->packed_ib;
    if (pib.page != 0xffff) {
        geometry::Span s;
        s.page = pib.page;
        s.offset = pib.offset;
        s.gen = pib.gen;
        geometry::release(gfx::BufferKind::Index, s, pib.bytes);
        pib.page = 0xffff;
        pib.gen = 0;
        pib.offset = 0;
        pib.bytes = 0;
    }
    pib.dev = nullptr;
    pib.pool_gen = 0;
    pib.rev = 0;
    pib.attempted = false;
    pib.first_index.clear();
    pib.index_count.clear();
    extra_->geo_cache.sub0_valid = false;
}

bool Mesh::try_build_packed_ib() {
    gfx::Device* dev = device();
    if (!dev || submesh_count_ <= 1 || ever_mutated_ || !extra_) return false;
    auto& pib = extra_->packed_ib;
    const uint64_t pgen = geometry::pool_generation();
    if (pib.attempted && pib.dev == dev && pib.pool_gen == pgen && pib.rev == index_revision_)
        return pib.page != 0xffff;
    if (auto_dropped_ && !has_cpu_data() && extra_->source) {
        if (!reload_from_source()) return false;
    }
    release_packed_ib();
    pib.attempted = true;
    pib.dev = dev;
    pib.pool_gen = pgen;
    pib.rev = index_revision_;

    bool fmt_set = false;
    gfx::AttribFormat fmt = gfx::AttribFormat::UInt16;
    size_t total_indices = 0;
    for (int i = 0; i < submesh_count_; ++i) {
        const MeshBlob* b = sub(i)->indices;
        if (!b || !b->size) continue;
        if (b->flags & MeshBlob::kNoCpuData) return false;
        if (!fmt_set) {
            fmt = b->format;
            fmt_set = true;
        } else if (b->format != fmt) {
            return false;
        }
        total_indices += gpu_index_count(b);
    }
    if (!fmt_set || total_indices == 0) return false;
    const size_t elem_bytes = gfx::attrib_format_bytes(fmt);
    if (elem_bytes != 2 && elem_bytes != 4) return false;
    const size_t total_bytes = total_indices * elem_bytes;
    constexpr size_t kMaxPackedIndexBytes = 8u * 1024u * 1024u;
    if (total_bytes > kMaxPackedIndexBytes) return false;

    std::vector<uint8_t> staged(total_bytes);
    pib.first_index.assign(size_t(submesh_count_), 0);
    pib.index_count.assign(size_t(submesh_count_), 0);
    size_t cursor_idx = 0;
    for (int i = 0; i < submesh_count_; ++i) {
        const MeshBlob* b = sub(i)->indices;
        if (!b || !b->size) continue;
        const size_t ic = gpu_index_count(b);
        pib.first_index[size_t(i)] = uint32_t(cursor_idx);
        pib.index_count[size_t(i)] = uint32_t(ic);
        uint8_t* dst = staged.data() + cursor_idx * elem_bytes;
        if (b->topology() == 2) {
            size_t o = 0;
            const uint8_t* src = b->data();
            for (size_t q = 0; q + 3 < b->count(); q += 4)
                for (size_t k : {0, 1, 2, 0, 2, 3}) {
                    std::memcpy(dst + o, src + (q + k) * elem_bytes, elem_bytes);
                    o += elem_bytes;
                }
        } else {
            std::memcpy(dst, b->data(), ic * elem_bytes);
        }
        cursor_idx += ic;
    }
    geometry::Span s;
    if (!geometry::alloc(gfx::BufferKind::Index, staged.data(), total_bytes, s)) {
        pib.first_index.clear();
        pib.index_count.clear();
        return false;
    }
    const uint32_t base_idx = s.offset / uint32_t(elem_bytes);
    for (int i = 0; i < submesh_count_; ++i) {
        if (pib.index_count[size_t(i)]) pib.first_index[size_t(i)] += base_idx;
    }
    pib.page = s.page;
    pib.gen = s.gen;
    pib.offset = s.offset;
    pib.pool_gen = geometry::pool_generation();
    pib.bytes = total_bytes;
    pib.index32 = (fmt == gfx::AttribFormat::UInt32);
    return true;
}

void Mesh::on_retire() {
    if (cull_watched_) bump_mesh_cull_epoch();
    texture_pack::forget_mesh(this);
    forget_mesh(this);
    forget_mesh_skin_cache(this);
    release_packed_ib();
    if (source_loaded_) {
        MeshBlob* all[kChannels];
        gather(all);
        for (MeshBlob* b : all) unref(b);
        for (int i = 0; i < submesh_count_; i++) unref(sub(i)->indices);
    }
    channels_[0] = channels_[1] = channels_[2] = nullptr;
    channel_mask_ = 0;
    sub0_ = SubMesh();
    submesh_count_ = 0;
    vertex_count_ = 0;
    dynamic_batch_indices_ = 0;
    source_loaded_ = true;
    auto_dropped_ = false;
    delete extra_;
    extra_ = nullptr;
    assets::note_possible_retired_bundle_release();
}

Mesh::~Mesh() {
    begin_destroy();
    if (cull_watched_) bump_mesh_cull_epoch();
    if (!retired_) {
        texture_pack::forget_mesh(this);
        forget_mesh(this);
    }
    forget_mesh_skin_cache(this);
    release_packed_ib();
    if (source_loaded_) {
        MeshBlob* all[kChannels];
        gather(all);
        for (MeshBlob* b : all) unref(b);
        for (int i = 0; i < submesh_count_; i++) unref(sub(i)->indices);
    }
    delete extra_;
}

MeshBlob* const* Mesh::channel_slot(int ch) const {
    if (!source_loaded_ || !has_channel(ch)) return nullptr;
    int k = popcount16(channel_mask_ & ((1u << ch) - 1));
    if (k < 3) return &channels_[k];
    const size_t idx = size_t(k - 3);
    return (extra_ && idx < extra_->channels.size()) ? &extra_->channels[idx] : nullptr;
}

const MeshBlob* Mesh::channel(int ch) const {
    ensure_loaded();
    MeshBlob* const* s = channel_slot(ch);
    return s ? *s : nullptr;
}

void Mesh::gather(MeshBlob* out[kChannels]) const {
    for (int ch = 0; ch < kChannels; ch++) {
        MeshBlob* const* s = channel_slot(ch);
        out[ch] = s ? *s : nullptr;
    }
}

void Mesh::scatter(MeshBlob* const in[kChannels]) {
    channel_mask_ = 0;
    int k = 0;
    if (extra_) extra_->channels.clear();
    for (int ch = 0; ch < kChannels; ch++) {
        if (!in[ch]) continue;
        channel_mask_ |= uint16_t(1u << ch);
        if (k < 3) channels_[k] = in[ch];
        else extra().channels.push_back(in[ch]);
        k++;
    }
    for (; k < 3; k++) channels_[k] = nullptr;
    if (extra_ && extra_->channels.empty()) extra_->channels.shrink_to_fit();
}

Mesh::Extra& Mesh::extra() {
    if (!extra_) extra_ = new Extra();
    return *extra_;
}

Mesh::SubMesh* Mesh::sub(int i) {
    if (i < 0 || i >= submesh_count_) return nullptr;
    return i == 0 ? &sub0_ : &extra_->submeshes[size_t(i - 1)];
}

const Mesh::SubMesh* Mesh::sub(int i) const { return const_cast<Mesh*>(this)->sub(i); }

serialize::ObjectRef Mesh::source() const { return extra_ ? extra_->source : serialize::ObjectRef(); }

void Mesh::set_source(serialize::ObjectRef r) {
    auto& e = extra();
    e.source = r;
    e.source_info = {};
}

const std::vector<Matrix4>& Mesh::bind_poses() const {
    ensure_loaded();
    static const std::vector<Matrix4> empty;
    return extra_ ? extra_->bind_poses : empty;
}

void Mesh::set_bind_poses(const std::vector<Matrix4>& poses) {
    ensure_loaded();
    extra().bind_poses = poses;
    if (poses.empty()) extra_->gpu_skin = {};
    changed();
}

void Mesh::freeze_submesh_bounds() {
    if (!submesh_count_ || (extra_ && !extra_->submesh_bounds.empty())) return;
    std::vector<Bounds> b(static_cast<size_t>(submesh_count_));
    for (int i = 0; i < submesh_count_; i++) submesh_bounds(i, b[size_t(i)].center, b[size_t(i)].extents);
    extra().submesh_bounds = std::move(b);
}

void Mesh::set_submesh_bounds(int i, const Vector3& c, const Vector3& e) {
    if (i < 0 || i >= submesh_count_) return;
    auto& sb = extra().submesh_bounds;
    if (sb.size() != size_t(submesh_count_)) sb.resize(size_t(submesh_count_), Bounds{{0, 0, 0}, {0, 0, 0}});
    sb[size_t(i)] = {c, e};
}

void Mesh::submesh_bounds(int i, Vector3& c, Vector3& e) const {
    c = e = {0, 0, 0};
    const SubMesh* s = sub(i);
    if (!s) return;
    if (extra_ && size_t(i) < extra_->submesh_bounds.size()) {
        c = extra_->submesh_bounds[size_t(i)].center;
        e = extra_->submesh_bounds[size_t(i)].extents;
        return;
    }
    ensure_loaded();
    s = sub(i);
    if (s && s->indices) bounds_of(channel(0), vertex_count_, s->indices, s->base_vertex, c, e);
}

// --- Mesh: Unity's API ---------------------------------------------------------------------------

void Mesh::invalidate_raw_vertex_buffers() {
    if (!extra_ || !extra_->raw_buffers) return;
    auto& rb = *extra_->raw_buffers;
    rb.attrs.clear();
    for (auto& st : rb.streams) {
        st.stride = 0;
        st.data.clear();
    }
}

void Mesh::invalidate_raw_index_buffers() {
    if (!extra_ || !extra_->raw_buffers) return;
    auto& rb = *extra_->raw_buffers;
    rb.index_count = 0;
    rb.index_data.clear();
    rb.submesh_descs.clear();
    rb.submesh_desc_valid.clear();
}

void Mesh::set_channel(int ch, gfx::AttribFormat format, int dim, const uint8_t* data, int count, bool recalc) {
    set_channel_internal(ch, format, dim, data, count, recalc, /*from_raw_vb=*/false);
}

void Mesh::set_channel_internal(int ch, gfx::AttribFormat format, int dim, const uint8_t* data, int count, bool recalc,
                                bool from_raw_vb) {
    if (ch < 0 || ch >= kChannels) return;
    if (!readable) {
        RWARN("mesh", "'%s': channel %d not set: the mesh isn't readable", name.c_str(), ch);
        return;
    }
    if (count <= 0 && ch == 0) {
        clear(false);
        if (recalc) recalculate_bounds();
        return;
    }
    if (count > 0) {
        if (dim < 1 || dim > 4 || format < gfx::AttribFormat::Float32 || format > gfx::AttribFormat::SInt32) return;
        const size_t fmt_bytes = gfx::attrib_format_bytes(format);
        size_t elem_bytes = 0, total_bytes = 0;
        if (fmt_bytes == 0 || !checked_mul_size(fmt_bytes, size_t(dim), elem_bytes) ||
            !checked_mul_size(size_t(count), elem_bytes, total_bytes) || total_bytes > UINT32_MAX)
            return;
        if (!data) return;
    }
    ensure_loaded();
    if (!from_raw_vb) invalidate_raw_vertex_buffers();
    // Fast path: non-empty channel update/insert without 14-channel gather/scatter.
    const bool resizing_other_channels = (ch == 0 && count > 0 && count != vertex_count_ && (channel_mask_ & ~uint16_t(1u)) != 0);
    if (count > 0 && resizing_other_channels) {
        if (!recalc) freeze_submesh_bounds();
        ever_mutated_ = true;
        // Resize other existing channels in place (reusing uninterned blob capacity after Clear(true) / FillMesh).
        for (uint16_t mask = uint16_t(channel_mask_ & ~uint16_t(1u)); mask != 0; mask &= uint16_t(mask - 1u)) {
            const int k = __builtin_ctz(mask);
            MeshBlob** slot = const_cast<MeshBlob**>(channel_slot(k));
            MeshBlob* b = *slot;
            size_t new_size = 0;
            if (!checked_mul_size(size_t(count), b->element_bytes(), new_size) || new_size > UINT32_MAX) return;
            if (can_reuse_uninterned_blob(b) && new_size <= b->capacity) {
                if (new_size > b->size) std::memset(const_cast<uint8_t*>(b->data()) + b->size, 0, new_size - b->size);
                b->size = uint32_t(new_size);
            } else {
                const size_t new_cap = can_reuse_uninterned_blob(b) ? grow_blob_capacity(new_size, b->capacity) : new_size;
                *slot = make_uninterned_blob_resized(MeshBlob::Vertex, b->format, b->dim, b->data(), b->size, new_size,
                                                     new_cap);
                unref(b);
            }
        }
        vertex_count_ = count;
        if (submesh_count_ == 0) set_submesh_count(1);
        const size_t bytes = size_t(count) * gfx::attrib_format_bytes(format) * size_t(dim);
        if (has_channel(0)) {
            MeshBlob** slot = const_cast<MeshBlob**>(channel_slot(0));
            MeshBlob* cur = *slot;
            if (can_reuse_uninterned_blob(cur) && bytes <= cur->capacity) {
                cur->format = format;
                cur->dim = uint8_t(dim);
                cur->size = uint32_t(bytes);
                if (bytes) std::memcpy(const_cast<uint8_t*>(cur->data()), data, bytes);
            } else {
                const size_t new_cap = can_reuse_uninterned_blob(cur) ? grow_blob_capacity(bytes, cur->capacity) : bytes;
                *slot = make_uninterned_blob(MeshBlob::Vertex, format, dim, data, bytes, new_cap);
                unref(cur);
            }
            changed();
            if (recalc) recalculate_bounds();
            return;
        }
        // Channel 0 not yet present while other channels exist: fall through to general insert path (vertex_count_ == count now).
    }
    if (count > 0 && !(ch == 0 && count != vertex_count_ && (channel_mask_ & ~uint16_t(1u)) != 0)) {
        if (ch != 0 && count != vertex_count_) {
            static LogOnceLimit logged;
            if (log_once_take(logged, 8) < 8)
                RWARN("mesh", "'%s': channel %d set with %d elements, but the mesh has %d vertices (ignored, as Unity does)",
                      name.c_str(), ch, count, vertex_count_);
            return;
        }
        const bool present = has_channel(ch);
        const int total = popcount16(channel_mask_);
        if (present || total < 3) {
            const size_t bytes = size_t(count) * gfx::attrib_format_bytes(format) * size_t(dim);
            if (present) {
                MeshBlob** slot = const_cast<MeshBlob**>(channel_slot(ch));
                MeshBlob* cur = *slot;
                // Byte-identical channel write: keep existing blob and revision untouched.
                if (cur && !(cur->flags & MeshBlob::kNoCpuData) && cur->format == format && cur->dim == dim &&
                    cur->size == bytes && (bytes == 0 || std::memcmp(cur->data(), data, bytes) == 0)) {
                    if (ch == 0) {
                        vertex_count_ = count;
                        if (submesh_count_ == 0) set_submesh_count(1);
                        if (recalc) recalculate_bounds();
                    }
                    return;
                }
                if (ch == 0) {
                    if (!recalc) freeze_submesh_bounds();
                    vertex_count_ = count;
                    if (submesh_count_ == 0) set_submesh_count(1);
                }
                ever_mutated_ = true;
                // In-place overwrite when exclusively owned, uninterned, not yet uploaded to GPU, and within capacity.
                if (can_reuse_uninterned_blob(cur) && bytes <= cur->capacity) {
                    cur->format = format;
                    cur->dim = uint8_t(dim);
                    cur->size = uint32_t(bytes);
                    if (bytes) std::memcpy(const_cast<uint8_t*>(cur->data()), data, bytes);
                    changed();
                    if (ch == 0 && recalc) recalculate_bounds();
                    return;
                }
                const size_t new_cap = can_reuse_uninterned_blob(cur) ? grow_blob_capacity(bytes, cur->capacity) : bytes;
                MeshBlob* b = make_uninterned_blob(MeshBlob::Vertex, format, dim, data, bytes, new_cap);
                unref(cur);
                *slot = b;
                changed();
                if (ch == 0 && recalc) recalculate_bounds();
                return;
            }
            if (ch == 0) {
                if (!recalc) freeze_submesh_bounds();
                vertex_count_ = count;
                if (submesh_count_ == 0) set_submesh_count(1);
            }
            MeshBlob* b = (dynamic || ever_mutated_)
                              ? make_uninterned_blob(MeshBlob::Vertex, format, dim, data, bytes)
                              : make_blob(MeshBlob::Vertex, format, dim, data, bytes);
            const int k = popcount16(channel_mask_ & ((1u << ch) - 1));
            for (int i = total; i > k; i--) channels_[i] = channels_[i - 1];
            channels_[k] = b;
            channel_mask_ |= uint16_t(1u << ch);
            changed();
            if (ch == 0 && recalc) recalculate_bounds();
            return;
        }
    }
    MeshBlob* all[kChannels];
    gather(all);
    if (count <= 0) {
        if (ch == 0) {
            clear(false);
            if (recalc) recalculate_bounds();
            return;
        }
        ever_mutated_ = true;
        changed();
        unref(all[ch]);
        all[ch] = nullptr;
        scatter(all);
        return;
    }
    if (ch == 0) {
        // The positions change: submesh bounds that follow from them are kept as they are now
        // unless they're recalculated below (Unity recalculates them only when asked).
        if (!recalc) freeze_submesh_bounds();
        if (count != vertex_count_) {
            ever_mutated_ = true;
            // A new vertex count: other channels keep their data, cut or padded with zeros.
            for (int k = 1; k < kChannels; k++) {
                MeshBlob* b = all[k];
                if (!b) continue;
                const size_t new_size = size_t(count) * b->element_bytes();
                all[k] = make_uninterned_blob_resized(MeshBlob::Vertex, b->format, b->dim, b->data(), b->size, new_size);
                unref(b);
            }
            vertex_count_ = count;
        }
        if (submesh_count_ == 0) set_submesh_count(1);
    } else if (count != vertex_count_) {
        static LogOnceLimit logged;
        if (log_once_take(logged, 8) < 8)
            RWARN("mesh", "'%s': channel %d set with %d elements, but the mesh has %d vertices (ignored, as Unity does)",
                  name.c_str(), ch, count, vertex_count_);
        return;
    }
    const size_t bytes = size_t(count) * gfx::attrib_format_bytes(format) * size_t(dim);
    if (all[ch]) ever_mutated_ = true;
    MeshBlob* b = (dynamic || ever_mutated_)
                      ? make_uninterned_blob(MeshBlob::Vertex, format, dim, data, bytes)
                      : make_blob(MeshBlob::Vertex, format, dim, data, bytes);
    unref(all[ch]);
    all[ch] = b;
    scatter(all);
    changed();
    if (ch == 0 && recalc) recalculate_bounds();
}

bool Mesh::get_channel(int ch, gfx::AttribFormat format, int dim, std::vector<uint8_t>& out) const {
    out.clear();
    return readable && read_channel(ch, format, dim, out);
}

bool Mesh::has_cpu_data() const {
    if (!source_loaded_) return true;
    for (int ch = 0; ch < kChannels; ch++)
        if (MeshBlob* const* s = channel_slot(ch); s && *s && ((*s)->flags & MeshBlob::kNoCpuData)) return false;
    for (int i = 0; i < submesh_count_; i++)
        if (const MeshBlob* b = sub(i)->indices; b && (b->flags & MeshBlob::kNoCpuData)) return false;
    return true;
}

bool Mesh::ensure_cpu_data() const {
    if (!source_loaded_) ensure_loaded();
    if (has_cpu_data()) return true;
    if (!auto_dropped_ || ever_mutated_ || !extra_ || !extra_->source) return false;
    if (!const_cast<Mesh*>(this)->reload_from_source() || !has_cpu_data()) return false;
    // A CPU consumer (collider, particles, UI, BakeMesh) needed CPU data after auto-drop; keep CPU blobs
    // resident rather than thrashing reload -> GPU upload -> auto-drop on every subsequent frame.
    suppress_auto_drop_ = true;
    return true;
}

bool Mesh::positions_collapsed() const {
    if (collapsed_revision_ == revision_) return collapsed_;
    ensure_loaded();
    if (collapsed_revision_ == revision_) return collapsed_;
    collapsed_revision_ = revision_;
    collapsed_ = false;
    if (vertex_count_ <= 0 || !has_channel(0)) return false;
    static thread_local std::vector<uint8_t> pos;
    if (!read_channel(0, gfx::AttribFormat::Float32, 3, pos) || pos.size() < size_t(vertex_count_) * 12 || pos.size() < 12)
        return false;
    float first[3];
    std::memcpy(first, pos.data(), 12);
    if (!std::isfinite(first[0]) || !std::isfinite(first[1]) || !std::isfinite(first[2])) return false;
    for (int32_t v = 1; v < vertex_count_; v++)
        if (std::memcmp(pos.data() + size_t(v) * 12, first, 12) != 0) return false;
    collapsed_ = true;
    return true;
}

bool Mesh::read_channel(int ch, gfx::AttribFormat format, int dim, std::vector<uint8_t>& out) const {
    out.clear();
    ensure_loaded();
    const MeshBlob* b = channel(ch);
    if (!b || !vertex_count_) return true;
    if (b->flags & MeshBlob::kNoCpuData) return false;
    size_t src_es = b->element_bytes(), src_cs = gfx::attrib_format_bytes(b->format);
    size_t dst_cs = gfx::attrib_format_bytes(format), dst_es = dst_cs * size_t(dim);
    out.assign(size_t(vertex_count_) * dst_es, 0);
    if (b->format == format && b->dim == dim) {
        std::memcpy(out.data(), b->data(), out.size());
        return true;
    }
    for (int v = 0; v < vertex_count_; v++)
        for (int c = 0; c < dim && c < b->dim; c++) {
            const uint8_t* src = b->data() + size_t(v) * src_es + size_t(c) * src_cs;
            uint8_t* dst = &out[size_t(v) * dst_es + size_t(c) * dst_cs];
            if (b->format == format) std::memcpy(dst, src, dst_cs);
            else write_component(format, read_component(b->format, src), dst);
        }
    return true;
}

void Mesh::set_submesh_count(int n) {
    if (!readable) {
        RWARN("mesh", "'%s': subMeshCount not set: the mesh isn't readable", name.c_str());
        return;
    }
    n = std::clamp(n, 0, 0xffff);
    if (n == submesh_count_) return;
    ensure_loaded();
    release_packed_ib();
    ++index_revision_;
    changed();
    for (int i = n; i < submesh_count_; i++) unref(sub(i)->indices);
    if (n == 0) sub0_ = SubMesh();
    if (n > 1) {
        extra().submeshes.resize(size_t(n - 1));
    } else if (extra_) {
        extra_->submeshes.clear();
        extra_->submeshes.shrink_to_fit();
    }
    // Frozen submesh bounds (see freeze_submesh_bounds): new submeshes start at zero, as Unity's.
    if (extra_ && !extra_->submesh_bounds.empty()) extra_->submesh_bounds.resize(size_t(n), Bounds{{0, 0, 0}, {0, 0, 0}});
    if (extra_ && extra_->raw_buffers) {
        auto& rb = *extra_->raw_buffers;
        if (rb.submesh_descs.size() > size_t(n)) rb.submesh_descs.resize(size_t(n));
        if (rb.submesh_desc_valid.size() > size_t(n)) rb.submesh_desc_valid.resize(size_t(n));
    }
    submesh_count_ = uint16_t(n);
}

void Mesh::set_indices(int submesh, int topology, const uint32_t* idx, int count, bool calc_bounds, int base_vertex) {
    set_indices_internal(submesh, topology, idx, count, calc_bounds, base_vertex, /*from_raw_ib=*/false);
}

bool Mesh::set_indices_internal(int submesh, int topology, const uint32_t* idx, int count, bool calc_bounds,
                                int base_vertex, bool from_raw_ib) {
    if (!readable) {
        RWARN("mesh", "'%s': indices not set: the mesh isn't readable", name.c_str());
        return false;
    }
    if (count < 0 || (count > 0 && !idx) || submesh < -1 || submesh >= kMaxSubMeshes || topology < 0 || topology > 5)
        return false;
    ensure_loaded();
    bool fits16 = true;
    for (int i = 0; i < count; i++) {
        if (int64_t(idx[i]) + base_vertex >= vertex_count_ || int64_t(idx[i]) + base_vertex < 0) {
            RWARN("mesh", "'%s': failed setting triangles: index %u references vertex %lld of %d", name.c_str(), idx[i],
                  (long long)(int64_t(idx[i]) + base_vertex), vertex_count_);
            return false;
        }
        if (idx[i] > 0xffff) fits16 = false;
    }
    size_t bytes = 0;
    if (!checked_mul_size(size_t(count), fits16 ? 2u : 4u, bytes) || bytes > UINT32_MAX) return false;
    if (!from_raw_ib) invalidate_raw_index_buffers();
    if (submesh < 0) {
        set_submesh_count(1);
        submesh = 0;
    } else if (submesh >= submesh_count_) {
        set_submesh_count(submesh + 1);
    }
    SubMesh* s = sub(submesh);
    if (!s) return false;
    const uint8_t kind = uint8_t(MeshBlob::Indices + topology);
    const gfx::AttribFormat fmt = fits16 ? gfx::AttribFormat::UInt16 : gfx::AttribFormat::UInt32;
    uint16_t stack_v[256];
    std::vector<uint16_t> heap_v;
    const void* src_bytes = idx;
    if (fits16) {
        uint16_t* dst = count <= 256 ? stack_v : (heap_v.resize(size_t(count)), heap_v.data());
        for (int i = 0; i < count; i++) dst[i] = uint16_t(idx[i]);
        src_bytes = dst;
    }
    MeshBlob* cur = s->indices;
    // Byte-identical index write: keep existing blob and revision untouched.
    if (cur && !(cur->flags & MeshBlob::kNoCpuData) && cur->kind == kind && cur->format == fmt && cur->size == bytes &&
        s->topology == uint8_t(topology) && s->base_vertex == base_vertex &&
        (bytes == 0 || std::memcmp(cur->data(), src_bytes, bytes) == 0)) {
        s->index_count = uint32_t(count);
        if (calc_bounds) recalculate_bounds();
        return true;
    }
    if (cur) ever_mutated_ = true;
    release_packed_ib();
    ++index_revision_;
    if (can_reuse_uninterned_blob(cur) && bytes <= cur->capacity) {
        cur->kind = kind;
        cur->format = fmt;
        cur->size = uint32_t(bytes);
        if (bytes) std::memcpy(const_cast<uint8_t*>(cur->data()), src_bytes, bytes);
        s->topology = uint8_t(topology);
        s->base_vertex = base_vertex;
        s->index_count = uint32_t(count);
        changed();
        if (extra_ && !extra_->submesh_bounds.empty() && size_t(submesh) < extra_->submesh_bounds.size()) {
            Bounds& sb = extra_->submesh_bounds[size_t(submesh)];
            bounds_of(channel(0), vertex_count_, cur, base_vertex, sb.center, sb.extents);
        }
        if (calc_bounds) recalculate_bounds();
        return true;
    }
    const size_t new_cap = can_reuse_uninterned_blob(cur) ? grow_blob_capacity(bytes, cur->capacity) : bytes;
    MeshBlob* b = (dynamic || ever_mutated_) ? make_uninterned_blob(kind, fmt, 1, src_bytes, bytes, new_cap)
                                             : make_blob(kind, fmt, 1, src_bytes, bytes);
    unref(cur);
    s->indices = b;
    s->topology = uint8_t(topology);
    s->base_vertex = base_vertex;
    s->index_count = uint32_t(count);
    changed();
    if (extra_ && !extra_->submesh_bounds.empty() && size_t(submesh) < extra_->submesh_bounds.size()) {
        Bounds& sb = extra_->submesh_bounds[size_t(submesh)];
        bounds_of(channel(0), vertex_count_, b, base_vertex, sb.center, sb.extents);
    }
    if (calc_bounds) recalculate_bounds();
    return true;
}

bool Mesh::get_indices(int submesh, bool apply_base_vertex, std::vector<uint32_t>& out) const {
    out.clear();
    return readable && read_indices(submesh, apply_base_vertex, out);
}

bool Mesh::read_indices(int submesh, bool apply_base_vertex, std::vector<uint32_t>& out) const {
    out.clear();
    ensure_loaded();
    const SubMesh* s = sub(submesh);
    if (!s || !s->indices) return s != nullptr;
    if (s->indices->flags & MeshBlob::kNoCpuData) return false;
    out.resize(s->indices->count());
    for (size_t i = 0; i < out.size(); i++)
        out[i] = index_at(s->indices, i) + (apply_base_vertex ? uint32_t(s->base_vertex) : 0u);
    return true;
}

const MeshBlob* Mesh::indices(int submesh) const {
    ensure_loaded();
    const SubMesh* s = sub(submesh);
    return s ? s->indices : nullptr;
}

int Mesh::topology(int submesh) const {
    const SubMesh* s = sub(submesh);
    return s ? s->topology : 0;
}

int32_t Mesh::base_vertex(int submesh) const {
    const SubMesh* s = sub(submesh);
    return s ? s->base_vertex : 0;
}

void Mesh::recalculate_bounds() {
    if (!readable) {
        RWARN("mesh", "'%s': bounds not recalculated: the mesh isn't readable", name.c_str());
        return;
    }
    ensure_loaded();
    changed();
    if (extra_) extra_->submesh_bounds.clear();  // they follow from the data again
    bounds_of(channel(0), vertex_count_, nullptr, 0, center, extents);
}

bool Mesh::static_batch_bounds(int first, int count, Vector3& c, Vector3& e) {
    if (first < 0 || count <= 0 || first > submesh_count_ - count) return false;
    if (!extra_ || extra_->submesh_bounds.empty()) {
        ensure_loaded();
        // All members share the combined mesh. Cache its indexed bounds once, as for UploadMeshData.
        freeze_submesh_bounds();
    }
    if (count == 1) {
        const SubMesh* s = sub(first);
        if (!s) return false;
        const bool has_idx = s->indices ? (s->indices->count() > 0) : (!source_loaded_ && s->index_count > 0);
        if (!has_idx) return false;
        submesh_bounds(first, c, e);
        return true;
    }
    return range_bounds(first, count, c, e);
}

bool Mesh::range_bounds(int first, int count, Vector3& c_out, Vector3& e_out) const {
    const bool have_cached_bounds = extra_ && !extra_->submesh_bounds.empty();
    const MeshBlob* pos = have_cached_bounds ? nullptr : channel(0);
    Vector3 lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    bool any = false;
    for (int i = first; i < first + count; i++) {
        const SubMesh* s = sub(i);
        if (!s) continue;
        const bool has_idx = s->indices ? (s->indices->count() > 0) : (!source_loaded_ && s->index_count > 0);
        if (!has_idx) continue;
        Vector3 c, e;
        if (have_cached_bounds && size_t(i) < extra_->submesh_bounds.size()) {
            const Bounds& b = extra_->submesh_bounds[size_t(i)];
            c = b.center;
            e = b.extents;
        } else {
            bounds_of(pos, vertex_count_, s->indices, s->base_vertex, c, e);
        }
        any = true;
        lo = {std::min(lo.x, c.x - e.x), std::min(lo.y, c.y - e.y), std::min(lo.z, c.z - e.z)};
        hi = {std::max(hi.x, c.x + e.x), std::max(hi.y, c.y + e.y), std::max(hi.z, c.z + e.z)};
    }
    if (!any) return false;
    c_out = {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
    e_out = {(hi.x - lo.x) * 0.5f, (hi.y - lo.y) * 0.5f, (hi.z - lo.z) * 0.5f};
    return true;
}

void Mesh::recalculate_normals() {
    if (vertex_count_ <= 0) return;
    if (!readable) {
        RWARN("mesh", "'%s': normals not recalculated: the mesh isn't readable", name.c_str());
        return;
    }
    ensure_loaded();
    const MeshBlob* pos = channel(0);
    float stack_n[64 * 3];
    std::vector<float> heap_n;
    float* n = nullptr;
    if (vertex_count_ <= 64) {
        std::memset(stack_n, 0, size_t(vertex_count_) * 3 * sizeof(float));
        n = stack_n;
    } else {
        heap_n.assign(size_t(vertex_count_) * 3, 0.0f);
        n = heap_n.data();
    }
    const bool fast_pos = pos && !(pos->flags & MeshBlob::kNoCpuData) && pos->format == gfx::AttribFormat::Float32 && pos->dim == 3;
    const float* pf = fast_pos ? reinterpret_cast<const float*>(pos->data()) : nullptr;
    auto add_tri = [&](uint32_t a, uint32_t b, uint32_t c) {
        Vector3 pa, pb, pc;
        if (fast_pos) {
            if (a >= uint32_t(vertex_count_) || b >= uint32_t(vertex_count_) || c >= uint32_t(vertex_count_)) return;
            const float* fa = pf + size_t(a) * 3;
            const float* fb = pf + size_t(b) * 3;
            const float* fc = pf + size_t(c) * 3;
            pa = {fa[0], fa[1], fa[2]};
            pb = {fb[0], fb[1], fb[2]};
            pc = {fc[0], fc[1], fc[2]};
        } else {
            if (!read_position(pos, vertex_count_, a, pa) || !read_position(pos, vertex_count_, b, pb) ||
                !read_position(pos, vertex_count_, c, pc))
                return;
        }
        // Unity accumulates unnormalized face cross products (area-weighted) before normalizing per vertex.
        const Vector3 u{pb.x - pa.x, pb.y - pa.y, pb.z - pa.z}, v{pc.x - pa.x, pc.y - pa.y, pc.z - pa.z};
        const Vector3 f{u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
        for (uint32_t k : {a, b, c}) {
            n[k * 3] += f.x;
            n[k * 3 + 1] += f.y;
            n[k * 3 + 2] += f.z;
        }
    };
    for (int si = 0; si < submesh_count_; si++) {
        const SubMesh* s = sub(si);
        if (!s->indices || (s->topology != 0 && s->topology != 2)) continue;
        const size_t ic = s->indices->count();
        const bool fast_idx = s->indices->format == gfx::AttribFormat::UInt16 && s->base_vertex == 0;
        const uint16_t* p16 = fast_idx ? reinterpret_cast<const uint16_t*>(s->indices->data()) : nullptr;
        auto idx_of = [&](size_t k) -> uint32_t {
            return fast_idx ? uint32_t(p16[k]) : (index_at(s->indices, k) + uint32_t(s->base_vertex));
        };
        if (s->topology == 0) {
            for (size_t i = 0; i + 2 < ic; i += 3) add_tri(idx_of(i), idx_of(i + 1), idx_of(i + 2));
        } else {
            for (size_t i = 0; i + 3 < ic; i += 4) {
                const uint32_t i0 = idx_of(i), i1 = idx_of(i + 1), i2 = idx_of(i + 2), i3 = idx_of(i + 3);
                add_tri(i0, i1, i2);
                add_tri(i0, i2, i3);
            }
        }
    }
    for (int i = 0; i < vertex_count_; i++) {
        float* p = &n[size_t(i) * 3];
        if (p[0] == 0.0f && p[1] == 0.0f) {
            if (p[2] > 0.0f) p[2] = 1.0f;
            else if (p[2] < 0.0f) p[2] = -1.0f;
            continue;
        }
        float len = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
        if (len > 0) {
            float inv = 1.0f / len;
            p[0] *= inv;
            p[1] *= inv;
            p[2] *= inv;
        }
    }
    set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(n), vertex_count_);
}

void Mesh::clear(bool keep_layout) {
    if (keep_layout && !source_loaded_) ensure_loaded();
    const bool had_blobs = source_loaded_;
    ever_mutated_ = true;
    release_packed_ib();
    changed();
    if (keep_layout) {
        // Keep each channel's format, dimension, and uninterned blob allocation (zeroing size in place)
        // so Graphic.workerMesh Clear(true) + SetVertices/SetColors/SetUVs avoids heap alloc/free churn.
        for (uint16_t mask = channel_mask_; mask != 0; mask &= uint16_t(mask - 1u)) {
            const int ch = __builtin_ctz(mask);
            MeshBlob** slot = const_cast<MeshBlob**>(channel_slot(ch));
            if (!slot) continue;
            MeshBlob* old = *slot;
            if (!old) continue;
            if (can_reuse_uninterned_blob(old)) {
                old->size = 0;
            } else {
                *slot = make_uninterned_blob(MeshBlob::Vertex, old->format, old->dim, nullptr, 0);
                unref(old);
            }
        }
    } else {
        if (had_blobs) {
            for (uint16_t mask = channel_mask_; mask != 0; mask &= uint16_t(mask - 1u)) {
                const int ch = __builtin_ctz(mask);
                MeshBlob** slot = const_cast<MeshBlob**>(channel_slot(ch));
                if (!slot) continue;
                unref(*slot);
                *slot = nullptr;
            }
        }
        channel_mask_ = 0;
        channels_[0] = channels_[1] = channels_[2] = nullptr;
        if (extra_) extra_->channels.clear();
    }
    vertex_count_ = 0;
    // One empty submesh, as Unity leaves it: preserve submesh 0's uninterned index blob capacity for reuse.
    if (had_blobs) {
        for (int i = 1; i < submesh_count_; i++) unref(sub(i)->indices);
    }
    if (extra_) extra_->submeshes.clear();
    if (had_blobs && submesh_count_ >= 1 && can_reuse_uninterned_blob(sub0_.indices)) {
        sub0_.indices->size = 0;
        sub0_.topology = 0;
        sub0_.base_vertex = 0;
        sub0_.index_count = 0;
    } else {
        if (had_blobs) unref(sub0_.indices);
        sub0_ = SubMesh();
    }
    submesh_count_ = 1;
    ++index_revision_;
    source_loaded_ = true;
    auto_dropped_ = false;
    suppress_auto_drop_ = false;
    if (extra_) {
        extra_->source = {};
        assets::note_possible_retired_bundle_release();
        extra_->source_info = {};
        extra_->gpu_skin = {};
        extra_->submesh_bounds.clear();
        extra_->bind_poses.clear();
        extra_->bone_bounds.clear();
        if (keep_layout && extra_->raw_buffers) {
            auto& rb = *extra_->raw_buffers;
            for (auto& st : rb.streams) st.data.clear();
            rb.index_count = 0;
            rb.index_data.clear();
            rb.submesh_descs.clear();
            rb.submesh_desc_valid.clear();
        } else {
            extra_->raw_buffers.reset();
        }
    }
    // Unity leaves Mesh.bounds untouched across Mesh.Clear(keepVertexLayout).
}

void Mesh::set_vertex_buffer_params(int32_t vertex_count, const VertexAttributeDesc* attrs, size_t attr_count) {
    if (!readable) {
        RWARN("mesh", "'%s': SetVertexBufferParams ignored: the mesh isn't readable", name.c_str());
        return;
    }
    if (vertex_count < 0) return;
    ensure_loaded();

    // Validate attributes and buffer byte sizes before mutating existing mesh channels.
    std::vector<Extra::RawVertexAttr> parsed_attrs;
    uint32_t stream_strides[Extra::RawBuffers::kMaxStreams] = {};
    size_t stream_bytes[Extra::RawBuffers::kMaxStreams] = {};
    uint16_t seen_attr_mask = 0;

    if (vertex_count > 0) {
        if (!attrs || attr_count == 0) return;
        constexpr int32_t kMaxFormat = int32_t(gfx::AttribFormat::SInt32);
        parsed_attrs.reserve(attr_count);
        for (size_t i = 0; i < attr_count; ++i) {
            const VertexAttributeDesc& d = attrs[i];
            if (d.attribute < 0 || d.attribute >= kChannels) return;
            if ((seen_attr_mask >> d.attribute) & 1u) return;
            if (d.format < 0 || d.format > kMaxFormat) return;
            if (d.dimension < 1 || d.dimension > 4) return;
            if (d.stream < 0 || d.stream >= Extra::RawBuffers::kMaxStreams) return;
            const auto fmt = gfx::AttribFormat(d.format);
            const size_t elem_bytes_sz = gfx::attrib_format_bytes(fmt) * size_t(d.dimension);
            if (elem_bytes_sz == 0 || elem_bytes_sz > UINT32_MAX) return;
            const uint32_t elem_bytes = uint32_t(elem_bytes_sz);
            if (elem_bytes > UINT32_MAX - stream_strides[d.stream]) return;
            size_t attr_total = 0;
            if (!checked_mul_size(size_t(vertex_count), size_t(elem_bytes), attr_total) || attr_total > UINT32_MAX)
                return;
            Extra::RawVertexAttr a{};
            a.attribute = d.attribute;
            a.format = fmt;
            a.dimension = d.dimension;
            a.stream = d.stream;
            a.offset = stream_strides[d.stream];
            a.bytes = elem_bytes;
            stream_strides[d.stream] += elem_bytes;
            seen_attr_mask |= uint16_t(1u << d.attribute);
            parsed_attrs.push_back(a);
        }
        for (int s = 0; s < Extra::RawBuffers::kMaxStreams; ++s) {
            if (stream_strides[s] == 0) continue;
            if (!checked_mul_size(size_t(vertex_count), size_t(stream_strides[s]), stream_bytes[s]) ||
                stream_bytes[s] > UINT32_MAX)
                return;
        }
    }

    auto& e = extra();
    if (!e.raw_buffers) e.raw_buffers = std::make_unique<Extra::RawBuffers>();
    auto& rb = *e.raw_buffers;
    rb.attrs.clear();
    for (auto& st : rb.streams) {
        st.stride = 0;
        st.data.clear();
    }

    // Drop existing vertex channel blobs while preserving index buffers and submesh descriptors.
    MeshBlob* all[kChannels] = {};
    gather(all);
    for (int ch = 0; ch < kChannels; ++ch) {
        unref(all[ch]);
        all[ch] = nullptr;
    }

    if (vertex_count == 0 || parsed_attrs.empty()) {
        scatter(all);
        vertex_count_ = 0;
        ever_mutated_ = true;
        changed();
        return;
    }

    rb.attrs = std::move(parsed_attrs);
    for (int s = 0; s < Extra::RawBuffers::kMaxStreams; ++s) {
        rb.streams[s].stride = stream_strides[s];
        if (stream_bytes[s] > 0) rb.streams[s].data.assign(stream_bytes[s], 0);
    }

    vertex_count_ = vertex_count;
    ever_mutated_ = true;
    for (const auto& a : rb.attrs) {
        const size_t bytes = size_t(vertex_count) * size_t(a.bytes);
        unref(all[a.attribute]);
        all[a.attribute] = make_uninterned_blob(MeshBlob::Vertex, a.format, a.dimension, nullptr, bytes);
    }
    scatter(all);
    if (submesh_count_ == 0) set_submesh_count(1);
    changed();

    // If submeshes were configured before vertices arrived, materialize their indices now.
    if (!rb.index_data.empty()) {
        for (size_t i = 0; i < rb.submesh_desc_valid.size() && i < size_t(submesh_count_); ++i) {
            if (rb.submesh_desc_valid[i]) apply_raw_submesh(int32_t(i), 8);
        }
    }
}

void Mesh::set_vertex_buffer_data(int32_t stream, const void* src_bytes, size_t dst_byte_offset, size_t byte_count,
                                  int32_t update_flags) {
    if (!readable) {
        RWARN("mesh", "'%s': SetVertexBufferData ignored: the mesh isn't readable", name.c_str());
        return;
    }
    if (!src_bytes || byte_count == 0 || !extra_ || !extra_->raw_buffers) return;
    if (stream < 0 || stream >= Extra::RawBuffers::kMaxStreams) return;
    auto& rb = *extra_->raw_buffers;
    auto& st = rb.streams[stream];
    if (st.stride == 0 || st.data.empty() || vertex_count_ <= 0) return;
    size_t required_bytes = 0;
    if (!checked_mul_size(size_t(vertex_count_), size_t(st.stride), required_bytes) || st.data.size() < required_bytes)
        return;
    if (dst_byte_offset >= st.data.size()) return;
    const size_t copy_n = std::min(byte_count, st.data.size() - dst_byte_offset);
    std::memcpy(st.data.data() + dst_byte_offset, src_bytes, copy_n);

    const bool recalc_bounds = !(update_flags & 8);
    std::vector<uint8_t> scratch;
    auto unpack_attr = [&](const Extra::RawVertexAttr& a) {
        if (uint64_t(a.offset) + uint64_t(a.bytes) > uint64_t(st.stride)) return;
        size_t total_bytes = 0;
        if (!checked_mul_size(size_t(vertex_count_), size_t(a.bytes), total_bytes) || total_bytes > UINT32_MAX) return;
        const bool do_recalc = (a.attribute == 0) && recalc_bounds;
        if (a.offset == 0 && a.bytes == st.stride) {
            set_channel_internal(a.attribute, a.format, a.dimension, st.data.data(), vertex_count_, do_recalc,
                                 /*from_raw_vb=*/true);
            return;
        }
        scratch.resize(total_bytes);
        const uint8_t* src = st.data.data() + a.offset;
        uint8_t* dst = scratch.data();
        const size_t stride = st.stride;
        const size_t elem = a.bytes;
        for (int32_t v = 0; v < vertex_count_; ++v) {
            std::memcpy(dst + size_t(v) * elem, src + size_t(v) * stride, elem);
        }
        set_channel_internal(a.attribute, a.format, a.dimension, scratch.data(), vertex_count_, do_recalc,
                             /*from_raw_vb=*/true);
    };

    // Unpack Position (channel 0) first if present in this stream so bounds and vertex count lead.
    for (const auto& a : rb.attrs) {
        if (a.stream == stream && a.attribute == 0) unpack_attr(a);
    }
    for (const auto& a : rb.attrs) {
        if (a.stream == stream && a.attribute != 0) unpack_attr(a);
    }
}

int32_t Mesh::vertex_buffer_stride(int32_t stream) const {
    if (stream < 0 || stream >= Extra::RawBuffers::kMaxStreams) return 0;
    if (extra_ && extra_->raw_buffers && !extra_->raw_buffers->attrs.empty())
        return int32_t(extra_->raw_buffers->streams[stream].stride);
    if (stream != 0) return 0;
    int32_t total = 0;
    for (int ch = 0; ch < kChannels; ++ch) {
        if (const MeshBlob* b = channel(ch)) total += int32_t(b->element_bytes());
    }
    return total;
}

int32_t Mesh::vertex_attribute_offset(int32_t attr) const {
    if (attr < 0 || attr >= kChannels) return 0;
    if (extra_ && extra_->raw_buffers && !extra_->raw_buffers->attrs.empty()) {
        for (const auto& a : extra_->raw_buffers->attrs) {
            if (a.attribute == attr) return int32_t(a.offset);
        }
        return 0;
    }
    int32_t off = 0;
    for (int ch = 0; ch < attr; ++ch) {
        if (const MeshBlob* b = channel(ch)) off += int32_t(b->element_bytes());
    }
    return has_channel(attr) ? off : 0;
}

int32_t Mesh::vertex_attribute_stream(int32_t attr) const {
    if (attr < 0 || attr >= kChannels) return 0;
    if (extra_ && extra_->raw_buffers && !extra_->raw_buffers->attrs.empty()) {
        for (const auto& a : extra_->raw_buffers->attrs) {
            if (a.attribute == attr) return a.stream;
        }
    }
    return 0;
}

void Mesh::set_index_buffer_params(int32_t index_count, int32_t index_format) {
    if (!readable) {
        RWARN("mesh", "'%s': SetIndexBufferParams ignored: the mesh isn't readable", name.c_str());
        return;
    }
    if (index_count < 0) return;
    const int32_t fmt = (index_format == 1) ? 1 : 0;
    const size_t elem_bytes = (fmt == 1) ? 4u : 2u;
    size_t total_bytes = 0;
    if (!checked_mul_size(size_t(index_count), elem_bytes, total_bytes) || total_bytes > UINT32_MAX) return;
    ensure_loaded();
    auto& e = extra();
    if (!e.raw_buffers) e.raw_buffers = std::make_unique<Extra::RawBuffers>();
    auto& rb = *e.raw_buffers;
    rb.index_count = index_count;
    rb.index_format = fmt;
    rb.index_data.assign(total_bytes, 0);
    // Invalidate previous submesh descriptors and rendered indices so stale submeshes cannot be resurrected.
    // Unity resets subMeshCount to 1 when SetIndexBufferParams reinitializes the index buffer.
    rb.submesh_descs.clear();
    rb.submesh_desc_valid.clear();
    if (extra_) extra_->submesh_bounds.clear();
    release_packed_ib();
    set_submesh_count(1);
    if (SubMesh* s0 = sub(0)) {
        unref(s0->indices);
        s0->indices = nullptr;
        s0->index_count = 0;
        s0->base_vertex = 0;
    }
    ++index_revision_;
    changed();
}

void Mesh::set_index_buffer_data(const void* src_bytes, size_t dst_byte_offset, size_t byte_count,
                                 int32_t update_flags) {
    if (!readable) {
        RWARN("mesh", "'%s': SetIndexBufferData ignored: the mesh isn't readable", name.c_str());
        return;
    }
    if (!src_bytes || byte_count == 0 || !extra_ || !extra_->raw_buffers) return;
    auto& rb = *extra_->raw_buffers;
    if (rb.index_data.empty() || dst_byte_offset >= rb.index_data.size()) return;
    const size_t copy_n = std::min(byte_count, rb.index_data.size() - dst_byte_offset);
    std::memcpy(rb.index_data.data() + dst_byte_offset, src_bytes, copy_n);

    const size_t elem_bytes = (rb.index_format == 1) ? 4u : 2u;
    const size_t write_end = dst_byte_offset + copy_n;
    const size_t n = std::min(rb.submesh_desc_valid.size(), size_t(submesh_count_));
    for (size_t i = 0; i < n; ++i) {
        if (!rb.submesh_desc_valid[i] || i >= rb.submesh_descs.size()) continue;
        const SubMeshDesc& d = rb.submesh_descs[i];
        if (d.index_start < 0 || d.index_count <= 0) continue;
        size_t sub_start = 0, sub_len = 0, sub_end = 0;
        if (!checked_mul_size(size_t(d.index_start), elem_bytes, sub_start) ||
            !checked_mul_size(size_t(d.index_count), elem_bytes, sub_len) ||
            !checked_add_size(sub_start, sub_len, sub_end)) {
            continue;
        }
        if (sub_start < write_end && dst_byte_offset < sub_end) {
            apply_raw_submesh(int32_t(i), update_flags);
        }
    }
}

bool Mesh::apply_raw_submesh(int32_t index, int32_t update_flags) {
    if (!extra_ || !extra_->raw_buffers) return false;
    auto& rb = *extra_->raw_buffers;
    if (index < 0 || index >= submesh_count_ || index >= kMaxSubMeshes) return false;
    if (size_t(index) >= rb.submesh_descs.size() || !rb.submesh_desc_valid[size_t(index)]) return false;
    SubMeshDesc& d = rb.submesh_descs[size_t(index)];
    const bool recalc_bounds = !(update_flags & 8);
    const bool has_custom_submesh_bounds = extra_ && !extra_->submesh_bounds.empty();

    auto update_bounds_for_submesh = [&]() {
        if (recalc_bounds) {
            if (has_custom_submesh_bounds) {
                Vector3 c{0, 0, 0}, e{0, 0, 0};
                if (const SubMesh* s = sub(index); s && s->indices) {
                    bounds_of(channel(0), vertex_count_, s->indices, s->base_vertex, c, e);
                }
                d.bounds_center = c;
                d.bounds_extents = e;
                set_submesh_bounds(index, c, e);
                bounds_of(channel(0), vertex_count_, nullptr, 0, center, extents);
            } else {
                submesh_bounds(index, d.bounds_center, d.bounds_extents);
            }
        } else {
            freeze_submesh_bounds();
            set_submesh_bounds(index, d.bounds_center, d.bounds_extents);
        }
    };

    if (d.index_count == 0) {
        if (recalc_bounds) {
            d.first_vertex = 0;
            d.vertex_count = 0;
        }
        set_indices_internal(index, d.topology, nullptr, 0, recalc_bounds && !has_custom_submesh_bounds, d.base_vertex,
                             /*from_raw_ib=*/true);
        update_bounds_for_submesh();
        return true;
    }

    const size_t elem_bytes = (rb.index_format == 1) ? 4u : 2u;
    size_t byte_off = 0, byte_len = 0, byte_end = 0;
    if (d.index_start < 0 || d.index_count < 0 ||
        uint64_t(d.index_start) + uint64_t(d.index_count) > uint64_t(rb.index_count) ||
        !checked_mul_size(size_t(d.index_start), elem_bytes, byte_off) ||
        !checked_mul_size(size_t(d.index_count), elem_bytes, byte_len) ||
        !checked_add_size(byte_off, byte_len, byte_end) || byte_end > rb.index_data.size()) {
        set_indices_internal(index, d.topology, nullptr, 0, recalc_bounds && !has_custom_submesh_bounds, d.base_vertex,
                             /*from_raw_ib=*/true);
        return false;
    }

    if (vertex_count_ <= 0) {
        // Vertices have not been set yet; keep descriptor pending and clear rendered indices until they arrive.
        set_indices_internal(index, d.topology, nullptr, 0, false, d.base_vertex, /*from_raw_ib=*/true);
        return true;
    }

    uint32_t stack_idx[256];
    std::vector<uint32_t> heap_idx;
    const uint32_t* src32 = nullptr;
    if (rb.index_format == 1) {
        src32 = reinterpret_cast<const uint32_t*>(rb.index_data.data() + byte_off);
    } else {
        uint32_t* dst = d.index_count <= 256 ? stack_idx : (heap_idx.resize(size_t(d.index_count)), heap_idx.data());
        const uint8_t* src = rb.index_data.data() + byte_off;
        for (int32_t i = 0; i < d.index_count; ++i) {
            uint16_t v = 0;
            std::memcpy(&v, src + size_t(i) * 2u, 2u);
            dst[i] = v;
        }
        src32 = dst;
    }

    int64_t min_v = INT64_MAX;
    int64_t max_v = INT64_MIN;
    for (int32_t i = 0; i < d.index_count; ++i) {
        const int64_t v = int64_t(src32[i]) + int64_t(d.base_vertex);
        if (v < 0 || v >= vertex_count_) {
            RWARN("mesh", "'%s': SetSubMesh %d index %u + baseVertex %d references vertex %lld of %d", name.c_str(),
                  index, src32[i], d.base_vertex, (long long)v, vertex_count_);
            set_indices_internal(index, d.topology, nullptr, 0, false, d.base_vertex, /*from_raw_ib=*/true);
            return false;
        }
        if (v < min_v) min_v = v;
        if (v > max_v) max_v = v;
    }

    if (!set_indices_internal(index, d.topology, src32, d.index_count, recalc_bounds && !has_custom_submesh_bounds,
                              d.base_vertex, /*from_raw_ib=*/true)) {
        return false;
    }

    if (recalc_bounds || d.vertex_count <= 0) {
        d.first_vertex = int32_t(min_v);
        d.vertex_count = int32_t(max_v - min_v + 1);
    }
    update_bounds_for_submesh();
    return true;
}

void Mesh::set_submesh(int32_t index, const SubMeshDesc& desc, int32_t update_flags) {
    if (!readable) {
        RWARN("mesh", "'%s': SetSubMesh ignored: the mesh isn't readable", name.c_str());
        return;
    }
    if (index < 0 || index >= kMaxSubMeshes) return;
    if (desc.topology < 0 || desc.topology > 5 || desc.index_start < 0 || desc.index_count < 0) return;
    ensure_loaded();

    const int32_t ib_count = (extra_ && extra_->raw_buffers) ? extra_->raw_buffers->index_count : 0;
    const size_t ib_bytes = (extra_ && extra_->raw_buffers) ? extra_->raw_buffers->index_data.size() : 0;
    const size_t elem_bytes = (extra_ && extra_->raw_buffers && extra_->raw_buffers->index_format == 1) ? 4u : 2u;
    if (uint64_t(desc.index_start) + uint64_t(desc.index_count) > uint64_t(ib_count)) {
        RWARN("mesh", "'%s': SetSubMesh %d index range [%d, +%d) exceeds index buffer count %d", name.c_str(), index,
              desc.index_start, desc.index_count, ib_count);
        return;
    }
    size_t byte_off = 0, byte_len = 0, byte_end = 0;
    if (desc.index_count > 0 && (!checked_mul_size(size_t(desc.index_start), elem_bytes, byte_off) ||
                                 !checked_mul_size(size_t(desc.index_count), elem_bytes, byte_len) ||
                                 !checked_add_size(byte_off, byte_len, byte_end) || byte_end > ib_bytes)) {
        return;
    }
    // Pre-validate index values against vertex_count_ (when vertices exist) before mutating descriptor/subMeshCount.
    if (desc.index_count > 0 && vertex_count_ > 0 && extra_ && extra_->raw_buffers) {
        const auto& rb = *extra_->raw_buffers;
        const uint8_t* raw = rb.index_data.data() + byte_off;
        for (int32_t i = 0; i < desc.index_count; ++i) {
            uint32_t idx_val = 0;
            if (rb.index_format == 1) {
                std::memcpy(&idx_val, raw + size_t(i) * 4u, 4u);
            } else {
                uint16_t v16 = 0;
                std::memcpy(&v16, raw + size_t(i) * 2u, 2u);
                idx_val = v16;
            }
            const int64_t v = int64_t(idx_val) + int64_t(desc.base_vertex);
            if (v < 0 || v >= vertex_count_) {
                RWARN("mesh", "'%s': SetSubMesh %d index %u + baseVertex %d references vertex %lld of %d", name.c_str(),
                      index, idx_val, desc.base_vertex, (long long)v, vertex_count_);
                return;
            }
        }
    }

    if (index >= submesh_count_) set_submesh_count(index + 1);
    if (!sub(index)) return;
    auto& e = extra();
    if (!e.raw_buffers) e.raw_buffers = std::make_unique<Extra::RawBuffers>();
    auto& rb = *e.raw_buffers;
    if (size_t(index) >= rb.submesh_descs.size()) {
        rb.submesh_descs.resize(size_t(index + 1));
        rb.submesh_desc_valid.resize(size_t(index + 1), 0);
    }
    rb.submesh_descs[size_t(index)] = desc;
    rb.submesh_desc_valid[size_t(index)] = 1;
    apply_raw_submesh(index, update_flags);
}

uint32_t Mesh::submesh_index_start(int32_t index) const {
    if (index < 0 || index >= submesh_count_) return 0u;
    if (extra_ && extra_->raw_buffers && size_t(index) < extra_->raw_buffers->submesh_descs.size() &&
        extra_->raw_buffers->submesh_desc_valid[size_t(index)]) {
        const int32_t s = extra_->raw_buffers->submesh_descs[size_t(index)].index_start;
        return s > 0 ? uint32_t(s) : 0u;
    }
    uint32_t start = 0;
    for (int32_t s = 0; s < index; ++s) {
        if (const MeshBlob* ib = indices(s)) start += ib->count();
    }
    return start;
}

Mesh::SubMeshDesc Mesh::get_submesh(int32_t index) const {
    SubMeshDesc d{};
    if (index < 0 || index >= submesh_count_) return d;
    if (extra_ && extra_->raw_buffers && size_t(index) < extra_->raw_buffers->submesh_descs.size() &&
        extra_->raw_buffers->submesh_desc_valid[size_t(index)]) {
        d = extra_->raw_buffers->submesh_descs[size_t(index)];
        submesh_bounds(index, d.bounds_center, d.bounds_extents);
        return d;
    }
    submesh_bounds(index, d.bounds_center, d.bounds_extents);
    d.topology = topology(index);
    uint32_t start = 0;
    for (int32_t s = 0; s < index; ++s) {
        if (const MeshBlob* ib = indices(s)) start += ib->count();
    }
    d.index_start = int32_t(start);
    const MeshBlob* ib = indices(index);
    d.index_count = ib ? int32_t(ib->count()) : 0;
    d.base_vertex = base_vertex(index);
    if (!ib || ib->count() == 0) {
        d.first_vertex = 0;
        d.vertex_count = 0;
    } else if (ib->flags & MeshBlob::kNoCpuData) {
        d.first_vertex = 0;
        d.vertex_count = vertex_count_;
    } else {
        int64_t min_v = INT64_MAX;
        int64_t max_v = INT64_MIN;
        const uint32_t n = ib->count();
        for (uint32_t k = 0; k < n; ++k) {
            const int64_t v = int64_t(index_at(ib, k)) + int64_t(d.base_vertex);
            if (v < min_v) min_v = v;
            if (v > max_v) max_v = v;
        }
        if (min_v <= max_v && min_v >= 0) {
            d.first_vertex = int32_t(min_v);
            d.vertex_count = int32_t(max_v - min_v + 1);
        }
    }
    return d;
}

bool Mesh::drop_cpu_data(bool preserve_packed_ib, bool reuse_uploaded) {
    const gfx::Device* dev = device();
    const bool using_packed_ib = preserve_packed_ib && extra_ && extra_->packed_ib.page != 0xffff &&
                                 extra_->packed_ib.dev == dev &&
                                 extra_->packed_ib.pool_gen == geometry::pool_generation() &&
                                 extra_->packed_ib.rev == index_revision_;
    if (!using_packed_ib) {
        if (reuse_uploaded) {
            // Preserve GPU index offsets if a caller (e.g. multi-submesh fallback run) already queried
            // submesh_index_info() on a shared interned index blob before calling geometry().
            for (int i = 0; i < submesh_count_; ++i) {
                const MeshBlob* ib = sub(i)->indices;
                if (ib && (ib->flags & MeshBlob::kUploaded) &&
                    ib->gpu_gen == uint16_t(geometry::pool_generation()) &&
                    !(ib->flags & MeshBlob::kNoCpuData) && ib->refs > 1)
                    return false;
            }
        }
        release_packed_ib();
    }
    // Every device copy first; the CPU data goes only once all of them exist.
    MeshBlob* all[kChannels];
    gather(all);
    MeshBlob* copies[kChannels] = {};
    bool ch_transferred[kChannels] = {};
    std::vector<MeshBlob*> index_copies(size_t(submesh_count_), nullptr);
    std::vector<uint8_t> idx_transferred(size_t(submesh_count_), 0);
    bool ok = true;
    for (int ch = 0; ch < kChannels && ok; ch++) {
        MeshBlob* src = all[ch];
        if (!src) continue;
        if (reuse_uploaded && src->refs == 1 && (src->flags & MeshBlob::kUploaded) &&
            src->gpu_gen == uint16_t(geometry::pool_generation())) {
            MeshBlob* b = gpu_only_header(src);
            b->gpu_page = src->gpu_page;
            b->gpu_gen = src->gpu_gen;
            b->gpu_offset = src->gpu_offset;
            b->flags |= MeshBlob::kUploaded;
            copies[ch] = b;
            ch_transferred[ch] = true;
        } else {
            ok = (copies[ch] = gpu_only_copy(src)) != nullptr;
        }
    }
    for (int i = 0; i < submesh_count_ && ok; i++) {
        MeshBlob* src = sub(i)->indices;
        if (!src) continue;
        if (using_packed_ib) {
            // All submeshes already live in extra_->packed_ib; keep only the metadata header.
            index_copies[size_t(i)] = gpu_only_header(src);
        } else if (reuse_uploaded && src->refs == 1 && (src->flags & MeshBlob::kUploaded) &&
                   src->gpu_gen == uint16_t(geometry::pool_generation())) {
            MeshBlob* b = gpu_only_header(src);
            b->gpu_page = src->gpu_page;
            b->gpu_gen = src->gpu_gen;
            b->gpu_offset = src->gpu_offset;
            b->flags |= MeshBlob::kUploaded;
            index_copies[size_t(i)] = b;
            idx_transferred[size_t(i)] = 1;
        } else {
            ok = (index_copies[size_t(i)] = gpu_only_copy(src)) != nullptr;
        }
    }
    if (!ok) {
        for (int ch = 0; ch < kChannels; ch++) {
            if (copies[ch] && ch_transferred[ch]) copies[ch]->flags &= ~MeshBlob::kUploaded;
            unref(copies[ch]);
        }
        for (int i = 0; i < submesh_count_; i++) {
            if (index_copies[size_t(i)] && idx_transferred[size_t(i)])
                index_copies[size_t(i)]->flags &= ~MeshBlob::kUploaded;
            unref(index_copies[size_t(i)]);
        }
        return false;
    }
    freeze_submesh_bounds();
    // Cache positions_collapsed() before releasing CPU position data so subsequent draw submission still
    // skips collapsed meshes (e.g. gather_packed_submesh_runs() -> geometry() -> submit_mesh_draw_runs()).
    (void)positions_collapsed();
    for (int ch = 0; ch < kChannels; ch++) {
        if (all[ch] && ch_transferred[ch]) all[ch]->flags &= ~MeshBlob::kUploaded;
        unref(all[ch]);
        all[ch] = copies[ch];
    }
    scatter(all);
    for (int i = 0; i < submesh_count_; i++) {
        SubMesh* s = sub(i);
        if (s->indices && idx_transferred[size_t(i)]) s->indices->flags &= ~MeshBlob::kUploaded;
        unref(s->indices);
        s->indices = index_copies[size_t(i)];
    }
    if (extra_) extra_->geo_cache = {};
    dynamic_batch_indices_ = 0;  // device-only copies retain the mesh revision
    return true;
}

void Mesh::upload_mesh_data(bool no_longer_readable) {
    if (!readable) return;
    ensure_loaded();
    if (no_longer_readable && (bind_poses().empty() || !has_channel(13))) {
        // Unity frees the CPU data once the device has it. Without a device copy the data stays,
        // and so does readability.
        if (drop_cpu_data()) readable = false;
        else RWARN("mesh", "'%s': UploadMeshData: no device copy could be made; the mesh keeps its data", name.c_str());
        return;
    }
    for (int ch = 0; ch < kChannels; ch++)
        if (MeshBlob* const* s = channel_slot(ch))
            if ((*s)->size) upload(*s);
    if (!try_build_packed_ib()) {
        for (int i = 0; i < submesh_count_; i++)
            if (sub(i)->indices && sub(i)->indices->size) upload(sub(i)->indices);
    }
    // CPU skinning needs the bind-pose channels even after scripts give up read access.
    if (no_longer_readable) readable = false;
}

namespace {
inline gfx::Topology mesh_topology_of(uint8_t topo) {
    switch (topo) {
        case 3: return gfx::Topology::Lines;
        case 4: return gfx::Topology::LineStrip;
        case 5: return gfx::Topology::Points;
        default: return gfx::Topology::Triangles;
    }
}
}  // namespace

bool Mesh::submesh_index_info_on(gfx::Device* dev, int submesh, gfx::Buffer*& index_buffer, bool& index32,
                                 gfx::Topology& topology, int32_t& base_vertex, uint32_t& first_index,
                                 uint32_t& index_count) {
    ensure_loaded();
    if (vertex_count_ <= 0 || !has_channel(0) || !dev) return false;
    if (submesh == 0 && extra_) {
        const auto& gc = extra_->geo_cache;
        if (gc.dev == dev && gc.pool_gen == geometry::pool_generation() && gc.rev == revision_ && gc.sub0_valid) {
            index_buffer = gc.sub0_index_buffer;
            index32 = gc.sub0_index32;
            topology = gc.sub0_topology;
            base_vertex = gc.sub0_base_vertex;
            first_index = gc.sub0_first_index;
            index_count = gc.sub0_index_count;
            return true;
        }
    }
    SubMesh* s = sub(submesh);
    if (!s || !s->indices || !gpu_index_count(s->indices)) return false;
    if (submesh_count_ > 1 && !ever_mutated_ && try_build_packed_ib()) {
        const auto& pib = extra_->packed_ib;
        const uint32_t ic = pib.index_count[size_t(submesh)];
        if (!ic) return false;
        index_buffer = geometry::buffer(gfx::BufferKind::Index, pib.page);
        index32 = pib.index32;
        first_index = pib.first_index[size_t(submesh)];
        index_count = ic;
    } else {
        if (!upload(s->indices)) return false;
        const MeshBlob* ib = s->indices;
        index_buffer = geometry::buffer(gfx::BufferKind::Index, ib->gpu_page);
        index32 = ib->format == gfx::AttribFormat::UInt32;
        index_count = uint32_t(gpu_index_count(ib));
        first_index = ib->gpu_offset / uint32_t(gfx::attrib_format_bytes(ib->format));
    }
    base_vertex = s->base_vertex;
    topology = mesh_topology_of(s->topology);
    if (submesh == 0 && extra_) {
        auto& gc = extra_->geo_cache;
        if (gc.dev == dev && gc.pool_gen == geometry::pool_generation() && gc.rev == revision_) {
            gc.sub0_index_buffer = index_buffer;
            gc.sub0_index32 = index32;
            gc.sub0_topology = topology;
            gc.sub0_base_vertex = base_vertex;
            gc.sub0_first_index = first_index;
            gc.sub0_index_count = index_count;
            gc.sub0_valid = true;
        }
    }
    return true;
}

bool Mesh::submesh_index_info(int submesh, gfx::Buffer*& index_buffer, bool& index32, gfx::Topology& topology,
                              int32_t& base_vertex, uint32_t& first_index, uint32_t& index_count) {
    return submesh_index_info_on(device(), submesh, index_buffer, index32, topology, base_vertex, first_index,
                                 index_count);
}

bool Mesh::gather_packed_submesh_runs(const int* submeshes, size_t count, gfx::DrawCall& base_call,
                                      gfx::VertexAttrib (&attribs)[kChannels],
                                      std::vector<gfx::DrawIndexRange>& out_ranges) {
    ensure_loaded();
    gfx::Device* dev = device();
    if (!dev || !submeshes || count == 0 || vertex_count_ <= 0 || !has_channel(0)) return false;
    if (submesh_count_ <= 1 || ever_mutated_ || !try_build_packed_ib()) return false;
    const auto& pib = extra_->packed_ib;
    const uint32_t* fi_arr = pib.first_index.data();
    const uint32_t* ic_arr = pib.index_count.data();
    const size_t n_subs = pib.index_count.size();

    out_ranges.clear();
    int first_valid = -1;
    uint8_t base_topo = 0;
    int32_t base_bv = 0;
    for (size_t i = 0; i < count; ++i) {
        const int subk = submeshes[i];
        if (subk < 0 || size_t(subk) >= n_subs) continue;
        const uint32_t ic = ic_arr[size_t(subk)];
        if (!ic) continue;
        const SubMesh* sm = sub(subk);
        if (!sm) continue;
        if (first_valid < 0) {
            first_valid = subk;
            base_topo = sm->topology;
            base_bv = sm->base_vertex;
        } else if (sm->topology != base_topo || sm->base_vertex != base_bv) {
            out_ranges.clear();
            return false;
        }
        const uint32_t fi = fi_arr[size_t(subk)];
        if (!out_ranges.empty() && out_ranges.back().first_index + out_ranges.back().index_count == fi) {
            out_ranges.back().index_count += ic;
        } else {
            out_ranges.push_back({fi, ic});
        }
    }
    if (first_valid < 0 || out_ranges.empty()) return true;
    if (!geometry(first_valid, base_call, attribs, nullptr)) {
        out_ranges.clear();
        return false;
    }
    return true;
}

uint32_t Mesh::dynamic_batch_index_count() {
    if (dynamic_batch_indices_ != UINT32_MAX) return dynamic_batch_indices_;
    // Reject large meshes from the header alone. Material, lighting and transform checks
    // belong to the renderer and must still run for every eligible instance.
    auto fits = [&] { return submesh_count_ == 1 && vertex_count_ > 0 && vertex_count_ <= 300; };
    if (!source_loaded_ && fits()) ensure_loaded();
    dynamic_batch_indices_ = 0;
    if (!fits() || !has_cpu_data()) return 0;
    const MeshBlob* pos = channel(0);
    if (!pos || !pos->size || pos->format != gfx::AttribFormat::Float32 || pos->dim != 3) return 0;
    const MeshBlob* nrm = channel(1);
    if (nrm && nrm->size && (nrm->format != gfx::AttribFormat::Float32 || nrm->dim != 3)) return 0;
    const MeshBlob* tan = channel(2);
    if (tan && tan->size && (tan->format != gfx::AttribFormat::Float32 || tan->dim != 4)) return 0;
    int active_channels = 0;
    for (uint16_t mask = channel_mask_; mask; mask &= uint16_t(mask - 1u)) {
        const MeshBlob* b = channel(__builtin_ctz(mask));
        if (b && b->size) ++active_channels;
    }
    if (vertex_count_ * active_channels > 900) return 0;
    const MeshBlob* ib = indices(0);
    const int topo = topology(0);
    if (!ib || (topo != 0 && topo != 2) || positions_collapsed()) return 0;
    dynamic_batch_indices_ = uint32_t(topo == 2 ? ib->count() / 4 * 6 : ib->count() / 3 * 3);
    return dynamic_batch_indices_;
}

bool pack_gpu_skin_stream(const Mesh& mesh, std::vector<GpuSkinVertex>& out) {
    const size_t bones = mesh.bind_poses().size();
    const auto* ids = mesh.channel(13);
    const auto* weights = mesh.channel(12);
    if (!bones || bones > 256 || !ids || !weights || !mesh.has_cpu_data() || mesh.vertex_count() <= 0 ||
        !ids->dim || ids->dim > 4 || !weights->dim || weights->dim > 4 ||
        ids->count() != uint32_t(mesh.vertex_count()) || weights->count() != uint32_t(mesh.vertex_count())) return false;
    out.resize(mesh.vertex_count());
    for (size_t v = 0; v < out.size(); ++v) {
        float i[4], w[4];
        ids->read_floats(v, i);
        weights->read_floats(v, w);
        float sum = 0;
        auto& dst = out[v];
        for (int k = 0; k < 4; ++k) {
            if (!std::isfinite(w[k]) || w[k] < 0) return false;
            // Even a zero-weight lane performs a palette load. Canonicalize its index.
            if (w[k] && (k >= ids->dim || !(i[k] >= 0 && i[k] < bones) || i[k] != std::floor(i[k]))) return false;
            dst.indices[k] = w[k] ? uint8_t(i[k]) : 0;
            sum += w[k];
        }
        // CPU leaves unbound vertices at rest. No palette row is reserved for that case.
        if (!(sum > 0) || !std::isfinite(sum)) return false;
        for (int k = 0; k < 4; ++k) dst.weights[k] = unity_math::float_to_half(w[k] / sum);
    }
    return true;
}

bool Mesh::prepare_gpu_skin() {
    ensure_loaded();
    auto* dev = device();
    if (!dev || !extra_ || extra_->bind_poses.empty()) return false;
    auto& stream = extra_->gpu_skin;
    if (stream.device == dev && stream.revision == revision_) return bool(stream.buffer);
    stream = {};
    stream.device = dev;
    stream.revision = revision_;
    std::vector<GpuSkinVertex> packed;
    if (!pack_gpu_skin_stream(*this, packed)) return false;
    stream.buffer = dev->create_buffer(gfx::BufferKind::Vertex, packed.size() * sizeof(GpuSkinVertex),
                                       packed.data(), gfx::BufferUsage::Static);
    if (!stream.buffer) stream.device = nullptr;  // retry transient allocation failures
    return bool(stream.buffer);
}

bool Mesh::geometry(int submesh, gfx::DrawCall& c, gfx::VertexAttrib (&attribs)[kChannels],
                    const gfx::VertexStream* skinned, bool gpu_skin) {
    ensure_loaded();
    if (gpu_skin && (skinned || !prepare_gpu_skin())) return false;
    gfx::Device* dev = device();
    if (vertex_count_ <= 0 || !has_channel(0) || !dev) return false;

    if (extra_) {
        auto& gc = extra_->geo_cache;
        if (gc.dev == dev && gc.pool_gen == geometry::pool_generation() && gc.rev == revision_ &&
            gc.skinned == bool(skinned) && gc.gpu_skin == gpu_skin && gc.attrib_count > 0) {
            if (submesh == 0 && gc.sub0_valid) {
                c.index_buffer = gc.sub0_index_buffer;
                c.index32 = gc.sub0_index32;
                c.topology = gc.sub0_topology;
                c.base_vertex = gc.sub0_base_vertex;
                c.first_index = gc.sub0_first_index;
                c.index_count = gc.sub0_index_count;
            } else if (!submesh_index_info_on(dev, submesh, c.index_buffer, c.index32, c.topology, c.base_vertex,
                                              c.first_index, c.index_count)) {
                return false;
            }
            if (skinned) c.streams[0] = *skinned;
            for (int i = skinned ? 1 : 0; i < gc.stream_count; ++i) c.streams[i] = gc.streams[i];
            c.attribs = gc.attribs;
            c.attrib_count = gc.attrib_count;
            c.stream_count = gc.stream_count;
            c.present_semantics = gc.present_semantics;
            return true;
        }
    }

    const SubMesh* req_sub = sub(submesh);
    if (!req_sub || !req_sub->indices || !gpu_index_count(req_sub->indices)) return false;

    // Automatic post-upload CPU drop for non-readable, unmutated, non-skinned meshes above the
    // CPU dynamic-batching vertex threshold (300), while preserving extra_->source and packed_ib.
    const bool auto_drop = !skinned && !readable && !ever_mutated_ && !suppress_auto_drop_ && vertex_count_ > 300 &&
                           (!extra_ || extra_->bind_poses.empty()) && !has_channel(13) &&
                           !texture_pack::active() && has_cpu_data();
    if (auto_drop) {
        if (submesh_count_ > 1) try_build_packed_ib();
        if (drop_cpu_data(/*preserve_packed_ib=*/true, /*reuse_uploaded=*/true)) {
            auto_dropped_ = true;
        }
    }

    if (!submesh_index_info_on(dev, submesh, c.index_buffer, c.index32, c.topology, c.base_vertex, c.first_index,
                               c.index_count))
        return false;

    int n = 0, streams = 0;
    uint8_t present_sem = gfx::DrawCall::kSemanticMaskValid;
    if (skinned) c.streams[streams++] = *skinned;
    for (uint16_t mask = channel_mask_; mask != 0; mask &= uint16_t(mask - 1u)) {
        const int ch = __builtin_ctz(mask);
        MeshBlob* const* slot = channel_slot(ch);
        if (!slot) continue;
        MeshBlob* b = *slot;
        if (!b->size) continue;
        if ((skinned || gpu_skin) && ch >= 12) continue;
        gfx::VertexAttrib& a = attribs[n];
        a.semantic = channel_semantic(ch, a.index);
        if (a.semantic == gfx::Semantic::Normal) present_sem |= gfx::DrawCall::kSemanticNormal;
        else if (a.semantic == gfx::Semantic::Tangent) present_sem |= gfx::DrawCall::kSemanticTangent;
        if (skinned && ch < 3) {
            constexpr uint32_t offsets[] = {offsetof(SkinnedVertex, position), offsetof(SkinnedVertex, normal),
                                            offsetof(SkinnedVertex, tangent)};
            a.format = gfx::AttribFormat::Float32;
            a.dim = ch == 2 ? 4 : 3;
            a.stream = 0;
            a.offset = offsets[ch];
        } else {
            if (!upload(b)) return false;
            a.format = b->format;
            a.dim = b->dim;
            a.stream = uint8_t(streams);
            a.offset = 0;
            c.streams[streams++] = {geometry::buffer(gfx::BufferKind::Vertex, b->gpu_page), gpu_stride(b), b->gpu_offset};
        }
        n++;
    }
    if (gpu_skin) {
        const auto s = uint8_t(streams);
        c.streams[streams++] = {extra_->gpu_skin.buffer.get(), sizeof(GpuSkinVertex), 0};
        attribs[n++] = {gfx::Semantic::BlendIndices, 0, gfx::AttribFormat::UInt8, 4, s, 0};
        attribs[n++] = {gfx::Semantic::BlendWeight, 0, gfx::AttribFormat::Float16, 4, s, offsetof(GpuSkinVertex, weights)};
    }
    c.attribs = attribs;
    c.attrib_count = n;
    c.stream_count = streams;
    c.present_semantics = present_sem;
    {
        auto& gc = extra().geo_cache;
        gc.skinned = skinned != nullptr;
        gc.gpu_skin = gpu_skin;
        gc.dev = dev;
        gc.pool_gen = geometry::pool_generation();
        gc.rev = revision_;
        gc.attrib_count = n;
        gc.stream_count = streams;
        gc.present_semantics = present_sem;
        if (n > 0) std::memcpy(gc.attribs, attribs, size_t(n) * sizeof(gfx::VertexAttrib));
        // Stream zero of a skinned draw belongs to the current renderer and frame.
        const int first = skinned ? 1 : 0;
        if (streams > first)
            std::memcpy(gc.streams + first, c.streams + first, size_t(streams - first) * sizeof(gfx::VertexStream));
        if (submesh == 0) {
            gc.sub0_index_buffer = c.index_buffer;
            gc.sub0_index32 = c.index32;
            gc.sub0_topology = c.topology;
            gc.sub0_base_vertex = c.base_vertex;
            gc.sub0_first_index = c.first_index;
            gc.sub0_index_count = c.index_count;
            gc.sub0_valid = true;
        } else {
            gc.sub0_valid = false;
        }
    }
    return true;
}

HeapBytes Mesh::native_bytes() const {
    HeapBytes h;
    h.add(sizeof(Mesh));
    h.add(string_heap_bytes(name));
    if (extra_) {
        h.add(sizeof(Extra));
        h.add(extra_->channels.capacity() * sizeof(MeshBlob*));
        h.add(extra_->submeshes.capacity() * sizeof(SubMesh));
        h.add(extra_->submesh_bounds.capacity() * sizeof(Bounds));
        h.add(extra_->bind_poses.capacity() * sizeof(Matrix4));
        h.add(extra_->bone_bounds.capacity() * sizeof(BoneBounds));
    }
    if (!source_loaded_) return h;
    // Uninterned and device-only copies belong to this mesh alone.
    for (int ch = 0; ch < kChannels; ch++)
        if (MeshBlob* const* s = channel_slot(ch); s && *s) {
            const MeshBlob* b = *s;
            if (!(b->flags & MeshBlob::kInterned))
                h.add(sizeof(MeshBlob) + ((b->flags & MeshBlob::kNoCpuData) ? 0u : size_t(std::max(b->size, b->capacity))));
        }
    for (int i = 0; i < submesh_count_; i++)
        if (const MeshBlob* b = sub(i)->indices)
            if (!(b->flags & MeshBlob::kInterned))
                h.add(sizeof(MeshBlob) + ((b->flags & MeshBlob::kNoCpuData) ? 0u : size_t(std::max(b->size, b->capacity))));
    return h;
}

namespace {

// Meshes in the data (Unity 2019+ layout; render/mesh_decode.h), read through a typed program with only the fields
// the decoder uses: the rest (blend shapes, ...) is skipped, never built. Compressed meshes
// (m_MeshCompression) aren't decoded and load without geometry, with a warning.
namespace ser = serialize;
#define MESH_OFF(T, m) static_cast<uint32_t>(offsetof(T, m))

static_assert(offsetof(Vector3, x) == 0 && offsetof(Vector3, y) == 4 && offsetof(Vector3, z) == 8,
              "Vector3 layout for serialized SubMesh.localAABB");

struct MeshHeaderRead {
    std::string name;
    int32_t compression = 0;
    int32_t vertex_count = 0;
    std::vector<SerializedMesh::Channel> channels;
    std::vector<SerializedMesh::SubMesh> submeshes;
    float center[3] = {0, 0, 0}, extent[3] = {0, 0, 0};
    bool readable = true;
};

struct MeshRead {
    std::string name;
    int32_t compression = 0;
    int32_t vertex_count = 0;
    std::vector<SerializedMesh::Channel> channels;
    std::vector<Matrix4> bind_poses;
    std::vector<BoneBounds> bone_bounds;
    std::vector<uint8_t> vertex_data;
    ser::unity::StreamRef stream;
    int32_t index_format = 0;
    std::vector<uint8_t> index_buffer;
    std::vector<SerializedMesh::SubMesh> submeshes;
    float center[3] = {0, 0, 0}, extent[3] = {0, 0, 0};
    bool readable = true;
};

const ser::Field kMeshChannelFields[] = {
    {"stream", ser::FieldKind::U8, MESH_OFF(SerializedMesh::Channel, stream)},
    {"offset", ser::FieldKind::U8, MESH_OFF(SerializedMesh::Channel, offset)},
    {"format", ser::FieldKind::U8, MESH_OFF(SerializedMesh::Channel, format)},
    {"dimension", ser::FieldKind::U8, MESH_OFF(SerializedMesh::Channel, dimension)},
};
const ser::FieldTable kMeshChannelTable = {"ChannelInfo", kMeshChannelFields, 4};
const ser::ArrayOps kMeshChannelVec = {&kMeshChannelTable, ser::vec_resize<std::vector<SerializedMesh::Channel>>,
                                       ser::vec_at<std::vector<SerializedMesh::Channel>>};

const ser::Field kMeshSubMeshFields[] = {
    {"firstByte", ser::FieldKind::U32, MESH_OFF(SerializedMesh::SubMesh, first_byte)},
    {"indexCount", ser::FieldKind::U32, MESH_OFF(SerializedMesh::SubMesh, index_count)},
    {"topology", ser::FieldKind::I32, MESH_OFF(SerializedMesh::SubMesh, topology)},
    {"baseVertex", ser::FieldKind::I32, MESH_OFF(SerializedMesh::SubMesh, base_vertex), nullptr, nullptr, true},
    {"firstVertex", ser::FieldKind::U32, MESH_OFF(SerializedMesh::SubMesh, first_vertex), nullptr, nullptr, true},
    {"vertexCount", ser::FieldKind::U32, MESH_OFF(SerializedMesh::SubMesh, vertex_count), nullptr, nullptr, true},
    {"localAABB.m_Center.x", ser::FieldKind::F32, MESH_OFF(SerializedMesh::SubMesh, local_center) + 0, nullptr, nullptr, true},
    {"localAABB.m_Center.y", ser::FieldKind::F32, MESH_OFF(SerializedMesh::SubMesh, local_center) + 4, nullptr, nullptr, true},
    {"localAABB.m_Center.z", ser::FieldKind::F32, MESH_OFF(SerializedMesh::SubMesh, local_center) + 8, nullptr, nullptr, true},
    {"localAABB.m_Extent.x", ser::FieldKind::F32, MESH_OFF(SerializedMesh::SubMesh, local_extents) + 0, nullptr, nullptr, true},
    {"localAABB.m_Extent.y", ser::FieldKind::F32, MESH_OFF(SerializedMesh::SubMesh, local_extents) + 4, nullptr, nullptr, true},
    {"localAABB.m_Extent.z", ser::FieldKind::F32, MESH_OFF(SerializedMesh::SubMesh, local_extents) + 8, nullptr, nullptr, true},
};
const ser::FieldTable kMeshSubMeshTable = {"SubMesh", kMeshSubMeshFields,
                                           sizeof kMeshSubMeshFields / sizeof kMeshSubMeshFields[0]};
const ser::ArrayOps kMeshSubMeshVec = {&kMeshSubMeshTable, ser::vec_resize<std::vector<SerializedMesh::SubMesh>>,
                                       ser::vec_at<std::vector<SerializedMesh::SubMesh>>};

// Header-only program for demand-loaded Meshes: skips vertex/index/skinning blobs and stream data.
const ser::Field kMeshHeaderFields[] = {
    {"m_Name", ser::FieldKind::String, MESH_OFF(MeshHeaderRead, name), nullptr, nullptr, true},
    {"m_MeshCompression", ser::FieldKind::I32, MESH_OFF(MeshHeaderRead, compression), nullptr, nullptr, true},
    {"m_VertexData.m_VertexCount", ser::FieldKind::I32, MESH_OFF(MeshHeaderRead, vertex_count)},
    {"m_VertexData.m_Channels", ser::FieldKind::Array, MESH_OFF(MeshHeaderRead, channels), nullptr, &kMeshChannelVec},
    {"m_SubMeshes", ser::FieldKind::Array, MESH_OFF(MeshHeaderRead, submeshes), nullptr, &kMeshSubMeshVec},
    {"m_LocalAABB.m_Center.x", ser::FieldKind::F32, MESH_OFF(MeshHeaderRead, center)},
    {"m_LocalAABB.m_Center.y", ser::FieldKind::F32, MESH_OFF(MeshHeaderRead, center) + 4},
    {"m_LocalAABB.m_Center.z", ser::FieldKind::F32, MESH_OFF(MeshHeaderRead, center) + 8},
    {"m_LocalAABB.m_Extent.x", ser::FieldKind::F32, MESH_OFF(MeshHeaderRead, extent)},
    {"m_LocalAABB.m_Extent.y", ser::FieldKind::F32, MESH_OFF(MeshHeaderRead, extent) + 4},
    {"m_LocalAABB.m_Extent.z", ser::FieldKind::F32, MESH_OFF(MeshHeaderRead, extent) + 8},
    {"m_IsReadable", ser::FieldKind::Bool, MESH_OFF(MeshHeaderRead, readable), nullptr, nullptr, true},
};
const ser::FieldTable kMeshHeaderTable = {"MeshHeader", kMeshHeaderFields,
                                          sizeof kMeshHeaderFields / sizeof kMeshHeaderFields[0]};

// Unity serializes e<row><column>. Matrix4 stores the columns contiguously.
#define BIND_FIELD(r, c) RADICAL_SER_FIELD(Matrix4, "e" #r #c, F32, m[4 * c + r])
const ser::Field kBindPoseFields[] = {
    BIND_FIELD(0, 0), BIND_FIELD(0, 1), BIND_FIELD(0, 2), BIND_FIELD(0, 3),
    BIND_FIELD(1, 0), BIND_FIELD(1, 1), BIND_FIELD(1, 2), BIND_FIELD(1, 3),
    BIND_FIELD(2, 0), BIND_FIELD(2, 1), BIND_FIELD(2, 2), BIND_FIELD(2, 3),
    BIND_FIELD(3, 0), BIND_FIELD(3, 1), BIND_FIELD(3, 2), BIND_FIELD(3, 3),
};
#undef BIND_FIELD
const ser::FieldTable kBindPoseTable = {"Matrix4x4f", kBindPoseFields, 16};
const ser::ArrayOps kBindPoseVec = {&kBindPoseTable, ser::vec_resize<std::vector<Matrix4>>,
                                    ser::vec_at<std::vector<Matrix4>>};
const ser::Field kBoneBoundsFields[] = {
    RADICAL_SER_STRUCT(BoneBounds, "m_Min", lo, &ser::unity::Vector3::kFields),
    RADICAL_SER_STRUCT(BoneBounds, "m_Max", hi, &ser::unity::Vector3::kFields),
};
const ser::FieldTable kBoneBoundsTable = {"MinMaxAABB", kBoneBoundsFields, 2};
const ser::ArrayOps kBoneBoundsVec = {&kBoneBoundsTable, ser::vec_resize<std::vector<BoneBounds>>,
                                      ser::vec_at<std::vector<BoneBounds>>};

const ser::Field kMeshFields[] = {
    RADICAL_SER_ARRAY_OPT(MeshRead, "m_BindPose", bind_poses, &kBindPoseVec),
    RADICAL_SER_ARRAY_OPT(MeshRead, "m_BonesAABB", bone_bounds, &kBoneBoundsVec),
    {"m_Name", ser::FieldKind::String, MESH_OFF(MeshRead, name), nullptr, nullptr, true},
    {"m_MeshCompression", ser::FieldKind::I32, MESH_OFF(MeshRead, compression), nullptr, nullptr, true},
    {"m_VertexData.m_VertexCount", ser::FieldKind::I32, MESH_OFF(MeshRead, vertex_count)},
    {"m_VertexData.m_Channels", ser::FieldKind::Array, MESH_OFF(MeshRead, channels), nullptr, &kMeshChannelVec},
    {"m_VertexData.m_DataSize", ser::FieldKind::Bytes, MESH_OFF(MeshRead, vertex_data)},
    {"m_StreamData", ser::FieldKind::Struct, MESH_OFF(MeshRead, stream), &ser::unity::StreamRef::kFields, nullptr, true},
    {"m_IndexFormat", ser::FieldKind::I32, MESH_OFF(MeshRead, index_format), nullptr, nullptr, true},
    {"m_IndexBuffer", ser::FieldKind::Bytes, MESH_OFF(MeshRead, index_buffer)},
    {"m_SubMeshes", ser::FieldKind::Array, MESH_OFF(MeshRead, submeshes), nullptr, &kMeshSubMeshVec},
    {"m_LocalAABB.m_Center.x", ser::FieldKind::F32, MESH_OFF(MeshRead, center)},
    {"m_LocalAABB.m_Center.y", ser::FieldKind::F32, MESH_OFF(MeshRead, center) + 4},
    {"m_LocalAABB.m_Center.z", ser::FieldKind::F32, MESH_OFF(MeshRead, center) + 8},
    {"m_LocalAABB.m_Extent.x", ser::FieldKind::F32, MESH_OFF(MeshRead, extent)},
    {"m_LocalAABB.m_Extent.y", ser::FieldKind::F32, MESH_OFF(MeshRead, extent) + 4},
    {"m_LocalAABB.m_Extent.z", ser::FieldKind::F32, MESH_OFF(MeshRead, extent) + 8},
    {"m_IsReadable", ser::FieldKind::Bool, MESH_OFF(MeshRead, readable), nullptr, nullptr, true},
};
const ser::FieldTable kMeshTable = {"Mesh", kMeshFields, sizeof kMeshFields / sizeof kMeshFields[0]};

bool read_serialized_mesh(ser::ObjectHandle h, std::string& name, SerializedMesh& s) {
    MeshRead d;
    if (!assets::db().load_into(h, kMeshTable, &d)) {
        RWARN("mesh", "mesh asset '%s' couldn't be read", name.c_str());
        return false;
    }
    name = std::move(d.name);
    if (d.compression != 0) {
        RWARN("mesh", "mesh asset '%s' is compressed (m_MeshCompression %d): loaded without geometry", name.c_str(),
              int(d.compression));
        return false;
    }
    s.vertex_count = d.vertex_count;
    s.channels = std::move(d.channels);
    s.bind_poses = std::move(d.bind_poses);
    s.bone_bounds = std::move(d.bone_bounds);
    s.vertex_data = std::move(d.vertex_data);
    if (!d.stream.empty() && !assets::db().read_stream(h.file, d.stream, s.vertex_data)) {
        RWARN("mesh", "mesh asset '%s': its streamed vertex data (%s) can't be read", name.c_str(), d.stream.path.c_str());
        return false;
    }
    s.index_format = d.index_format;
    s.index_buffer = std::move(d.index_buffer);
    s.submeshes = std::move(d.submeshes);
    s.center = {d.center[0], d.center[1], d.center[2]};
    s.extents = {d.extent[0], d.extent[1], d.extent[2]};
    s.readable = d.readable;
    return true;
}

}  // namespace

void Mesh::ensure_loaded() const {
    if (source_loaded_) return;
    const_cast<Mesh*>(this)->reload_from_source();
}

bool Mesh::reload_from_source() {
    dynamic_batch_indices_ = UINT32_MAX;
    const bool was_unloaded = !source_loaded_;
    const serialize::ObjectRef src = source();
    auto reset_empty_header = [&]() {
        if (!was_unloaded) return;
        const bool had_header_state = (vertex_count_ != 0 || channel_mask_ != 0 || submesh_count_ != 1);
        channels_[0] = channels_[1] = channels_[2] = nullptr;
        channel_mask_ = 0;
        vertex_count_ = 0;
        sub0_ = SubMesh();
        submesh_count_ = 1;
        if (extra_) {
            extra_->channels.clear();
            extra_->submeshes.clear();
            extra_->submesh_bounds.clear();
        }
        if (had_header_state) {
            ++index_revision_;
            changed();
        }
    };
    source_loaded_ = true;
    if (!src) {
        reset_empty_header();
        return false;
    }

    serialize::AssetDatabase& db = assets::db();
    serialize::ScopedSourceRead lookup(db, src, extra_->source_info);
    const serialize::ObjectHandle h = lookup.handle;
    if (!h) {
        reset_empty_header();
        return false;
    }

    SerializedMesh s;
    std::string loaded_name = name;
    if (!read_serialized_mesh(h, loaded_name, s)) {
        reset_empty_header();
        return false;
    }

    // Preserve logical identity, revision, watch flags, readability, bounds, and any user edits
    // to name/bounds/dynamic made before the blobs were materialized.
    const uint64_t saved_rev = revision_;
    const uint32_t saved_index_rev = index_revision_;
    const uint64_t saved_collapsed_rev = collapsed_revision_;
    const bool saved_collapsed = collapsed_;
    const bool saved_readable = readable;
    const bool saved_ever_mutated = ever_mutated_;
    const bool saved_phys_watched = physics3d_watched_;
    const bool saved_cull_watched = cull_watched_;
    const bool saved_cull_dynamic = cull_dynamic_;
    const bool saved_auto_dropped = auto_dropped_;
    const Vector3 saved_center = center;
    const Vector3 saved_extents = extents;
    std::vector<Bounds> saved_submesh_bounds;
    if (extra_ && !extra_->submesh_bounds.empty()) saved_submesh_bounds = extra_->submesh_bounds;

    // Back up existing GPU-only blobs, packed_ib, and geo_cache on late reloads so a decode failure
    // leaves working GPU geometry completely intact.
    MeshBlob* old_ch[kChannels] = {};
    SubMesh old_sub0{};
    std::vector<SubMesh> old_extra_subs;
    std::vector<Matrix4> old_bind_poses;
    std::vector<BoneBounds> old_bone_bounds;
    uint64_t old_bone_bounds_rev = 0;
    Extra::PackedIB old_packed_ib{};
    Extra::GeoCache old_geo_cache{};
    const int32_t old_vertex_count = vertex_count_;
    const uint16_t old_channel_mask = channel_mask_;
    const uint16_t old_submesh_count = submesh_count_;
    if (!was_unloaded) {
        gather(old_ch);
        old_sub0 = sub0_;
        if (extra_) {
            old_extra_subs = std::move(extra_->submeshes);
            old_bind_poses = std::move(extra_->bind_poses);
            old_bone_bounds = std::move(extra_->bone_bounds);
            old_bone_bounds_rev = extra_->bone_bounds_revision;
            old_packed_ib = std::move(extra_->packed_ib);
            extra_->packed_ib = {};
            old_geo_cache = extra_->geo_cache;
            extra_->geo_cache = {};
        }
    } else {
        release_packed_ib();
        if (extra_) extra_->geo_cache = {};
    }
    channels_[0] = channels_[1] = channels_[2] = nullptr;
    channel_mask_ = 0;
    vertex_count_ = 0;
    if (extra_) {
        extra_->channels.clear();
        extra_->submeshes.clear();
        extra_->submesh_bounds.clear();
        extra_->bind_poses.clear();
        extra_->bone_bounds.clear();
        extra_->bone_bounds_revision = 0;
    }
    sub0_ = SubMesh();
    submesh_count_ = 1;

    // Decode with watch/mutation side-effects suppressed so revision_, cull_dynamic_,
    // physics3d_revision, and ever_mutated_ remain unchanged.
    readable = true;
    ever_mutated_ = false;
    physics3d_watched_ = false;
    cull_watched_ = false;
    cull_dynamic_ = false;

    std::string why;
    const bool ok = decode_serialized_mesh(s, this, &why);
    if (!ok) {
        RWARN("mesh", "mesh asset '%s' loaded without geometry: %s", name.c_str(), why.c_str());
        // Clean up any partial blobs created during the failed decode.
        release_packed_ib();
        MeshBlob* partial_ch[kChannels];
        gather(partial_ch);
        for (MeshBlob* b : partial_ch) unref(b);
        for (int i = 0; i < submesh_count_; ++i) {
            if (SubMesh* sm = sub(i)) {
                unref(sm->indices);
                sm->indices = nullptr;
            }
        }
        channels_[0] = channels_[1] = channels_[2] = nullptr;
        channel_mask_ = 0;
        vertex_count_ = 0;
        sub0_ = SubMesh();
        submesh_count_ = 1;
        if (extra_) {
            extra_->channels.clear();
            extra_->submeshes.clear();
            extra_->submesh_bounds.clear();
            extra_->bind_poses.clear();
            extra_->bone_bounds.clear();
            extra_->bone_bounds_revision = 0;
            extra_->geo_cache = {};
        }
        readable = saved_readable;
        ever_mutated_ = saved_ever_mutated;
        physics3d_watched_ = saved_phys_watched;
        cull_watched_ = saved_cull_watched;
        cull_dynamic_ = saved_cull_dynamic;
        center = saved_center;
        extents = saved_extents;
        extra().source = src;
        if (!was_unloaded) {
            // Restore the previous live GPU-only state verbatim.
            vertex_count_ = old_vertex_count;
            channel_mask_ = old_channel_mask;
            scatter(old_ch);
            sub0_ = old_sub0;
            submesh_count_ = old_submesh_count;
            auto_dropped_ = saved_auto_dropped;
            revision_ = saved_rev;
            index_revision_ = saved_index_rev;
            collapsed_revision_ = saved_collapsed_rev;
            collapsed_ = saved_collapsed;
            extra_->submeshes = std::move(old_extra_subs);
            extra_->submesh_bounds = std::move(saved_submesh_bounds);
            extra_->bind_poses = std::move(old_bind_poses);
            extra_->bone_bounds = std::move(old_bone_bounds);
            extra_->bone_bounds_revision = old_bone_bounds_rev;
            extra_->packed_ib = std::move(old_packed_ib);
            extra_->geo_cache = old_geo_cache;
        } else {
            // Initial demand-load failed after publishing non-empty header counts: bump revision.
            auto_dropped_ = false;
            collapsed_revision_ = 0;
            collapsed_ = false;
            index_revision_ = saved_index_rev + 1;
            revision_ = next_revision(physics3d_watched_, cull_watched_);
        }
        return false;
    }

    // Decode succeeded: release backed-up GPU-only blobs and old packed_ib.
    if (!was_unloaded) {
        if (old_packed_ib.page != 0xffff) {
            geometry::Span sp;
            sp.page = old_packed_ib.page;
            sp.offset = old_packed_ib.offset;
            sp.gen = old_packed_ib.gen;
            geometry::release(gfx::BufferKind::Index, sp, old_packed_ib.bytes);
        }
        for (MeshBlob* b : old_ch) unref(b);
        unref(old_sub0.indices);
        for (SubMesh& sm : old_extra_subs) unref(sm.indices);
    }

    // Restore preserved metadata, revision, and source reference.
    revision_ = saved_rev;
    index_revision_ = saved_index_rev + (was_unloaded ? 0u : 1u);
    collapsed_revision_ = saved_collapsed_rev;
    collapsed_ = saved_collapsed;
    readable = saved_readable;
    ever_mutated_ = saved_ever_mutated;
    physics3d_watched_ = saved_phys_watched;
    cull_watched_ = saved_cull_watched;
    cull_dynamic_ = saved_cull_dynamic;
    auto_dropped_ = false;
    center = saved_center;
    extents = saved_extents;
    extra().source = src;
    if (extra_) {
        if (!saved_submesh_bounds.empty() && saved_submesh_bounds.size() == size_t(submesh_count_)) {
            extra_->submesh_bounds = std::move(saved_submesh_bounds);
        }
        if (!extra_->bone_bounds.empty()) extra_->bone_bounds_revision = saved_rev;
        extra_->rigid_single_bone_rev = 0;
    }
    return true;
}

struct MeshLoader {
    static Object* load(serialize::ObjectHandle h) {
        auto* m = new Mesh();
        m->set_source(serialize::ObjectRef::from(h));
        m->extra_->source_info.remember(h);
        m->managed_class = render_classes().mesh;

        MeshHeaderRead hdr;
        if (!assets::db().load_into(h, kMeshHeaderTable, &hdr)) {
            RWARN("mesh", "mesh asset '%s' couldn't be read", m->name.c_str());
            return m;
        }
        m->name = std::move(hdr.name);
        if (hdr.compression != 0) {
            RWARN("mesh", "mesh asset '%s' is compressed (m_MeshCompression %d): loaded without geometry",
                  m->name.c_str(), int(hdr.compression));
            return m;
        }
        if (hdr.vertex_count <= 0) {
            RWARN("mesh", "mesh asset '%s' loaded without geometry: no vertices", m->name.c_str());
            return m;
        }
        if (hdr.channels.empty() || hdr.channels.size() > size_t(Mesh::kChannels) || !hdr.channels[0].components()) {
            RWARN("mesh", "mesh asset '%s' loaded without geometry: no position channel", m->name.c_str());
            return m;
        }
        for (const SerializedMesh::Channel& c : hdr.channels) {
            if (!c.components()) continue;
            if (c.stream >= 4) {
                RWARN("mesh", "mesh asset '%s' loaded without geometry: channel in stream %u", m->name.c_str(),
                      unsigned(c.stream));
                return m;
            }
            if (c.format > uint8_t(gfx::AttribFormat::SInt32)) {
                RWARN("mesh", "mesh asset '%s' loaded without geometry: unknown vertex format %u", m->name.c_str(),
                      unsigned(c.format));
                return m;
            }
        }
        for (const SerializedMesh::SubMesh& sm : hdr.submeshes) {
            if (sm.topology != 0 && (sm.topology < 2 || sm.topology > 5)) {
                RWARN("mesh", "mesh asset '%s' loaded without geometry: submesh topology %d isn't a MeshTopology",
                      m->name.c_str(), sm.topology);
                return m;
            }
        }

        m->vertex_count_ = hdr.vertex_count;
        uint16_t mask = 0;
        for (size_t ch = 0; ch < hdr.channels.size() && ch < size_t(Mesh::kChannels); ++ch) {
            if (hdr.channels[ch].components()) mask |= uint16_t(1u << ch);
        }
        m->channel_mask_ = mask;
        const size_t nsub = std::clamp<size_t>(std::max<size_t>(1, hdr.submeshes.size()), 1, 0xffff);
        m->submesh_count_ = uint16_t(nsub);
        m->sub0_ = Mesh::SubMesh();
        if (nsub > 1) m->extra().submeshes.assign(nsub - 1, Mesh::SubMesh());
        for (size_t i = 0; i < hdr.submeshes.size() && i < nsub; ++i) {
            Mesh::SubMesh* sm = m->sub(int(i));
            sm->topology = uint8_t(hdr.submeshes[i].topology);
            sm->base_vertex = hdr.submeshes[i].base_vertex;
            sm->index_count = hdr.submeshes[i].index_count;
        }
        const Vector3 bounds_center{hdr.center[0], hdr.center[1], hdr.center[2]};
        const Vector3 bounds_extents{hdr.extent[0], hdr.extent[1], hdr.extent[2]};
        if (mesh_submeshes_have_local_aabb(hdr.submeshes, bounds_extents)) {
            auto& sb = m->extra().submesh_bounds;
            sb.assign(nsub, Mesh::Bounds{{0, 0, 0}, {0, 0, 0}});
            for (size_t i = 0; i < hdr.submeshes.size() && i < nsub; ++i) {
                sb[i].center = hdr.submeshes[i].local_center;
                sb[i].extents = hdr.submeshes[i].local_extents;
            }
        }
        m->center = bounds_center;
        m->extents = bounds_extents;
        m->readable = hdr.readable;
        m->source_loaded_ = false;
        m->auto_dropped_ = false;
        // Decode CPU geometry while loading the asset. GPU upload and the
        // normal post-upload CPU data policy still run on first use.
        if (env_switch("RADICAL_MESH_PRELOAD", false)) m->ensure_loaded();
        return m;
    }
};

namespace {

Object* load_mesh(serialize::ObjectHandle h) { return MeshLoader::load(h); }

const bool g_registered = (assets::register_factory(ClassID::Mesh, load_mesh), true);

}  // namespace

}  // namespace radical::render
