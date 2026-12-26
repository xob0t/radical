// The queue's draws (Graphics.DrawMesh, the quad batches) as one camera draws them: resolved, sorted and merged
// into batches where that is provably the same as drawing them one by one.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <strings.h>
#include <vector>

#include "core/env_switch.h"
#include "core/log.h"
#include "render/camera.h"
#include "render/lighting.h"
#include "render/renderer.h"
#include "render/renderer_internal.h"
#include "render/ring_space.h"
#include "render/texture_pack.h"

namespace radical::render {

using namespace detail;

namespace {

// --- batching ---------------------------------------------------------------------------------
//
// Consecutive items of a camera's sorted queue merge into one draw when that is provably the
// same as drawing them one by one:
//   - each has exactly one pass the camera draws, and its subshader doesn't say
//     DisableBatching = True;
//   - the pass sends the device exactly the same programs, pipeline state, constants, textures
//     and samplers for each, apart from the object matrix (compared byte for byte, prepared
//     with an identity matrix);
//   - the meshes have CPU data (readable or not), small (kMaxItemVertices), triangle or quad lists, with the same
//     channels in the same formats;
//   - and either every matrix is bit-identical (the batch draws with it, vertices untouched), or
//     the vertices are moved to world space on the CPU and drawn with an identity matrix. That
//     needs a pass whose only per-object value is unity_ObjectToWorld, read by the vertex
//     program alone, which reads no normals or tangents (all from the reflection data), and
//     whose vertex program uses the position only as mul(unity_ObjectToWorld, float4(p, 1)) in
//     FXC's mul/mad/mad/add form (render/dxbc_scan.h); finite float3 positions; and axis-aligned
//     finite matrices (no rotation or shear, bottom row 0 0 0 1). Then the GPU computes each
//     world coordinate as round(round(p * s) + t), fused mad or not (the other products are
//     exact zeros), which the CPU repeats exactly, and an identity matrix passes world
//     positions through unchanged.
// Items are never reordered, and a batch draws its items' triangles in their order, so blending
// gives the same result. Programs that read SV_VertexID, SV_InstanceID or SV_PrimitiveID (or
// another generated value) are never batched: merging renumbers vertices and primitives.

constexpr uint32_t kMaxItemVertices = 256;
constexpr uint32_t kMaxBatchVertices = 65535;  // 16-bit indices
constexpr size_t kRingVertexBytes = size_t(4) << 20, kRingIndexBytes = size_t(1) << 20;

}  // namespace

namespace detail {

bool batching_enabled() {
    static int on = -1;
    if (on < 0) {
        on = env_switch("RADICAL_BATCHING", true);
        if (!on) RLOG("render", "draw batching off (RADICAL_BATCHING=0)");
    }
    return on != 0;
}

bool subshader_disables_batching(const SubShader& sub) {
    for (auto& t : sub.tags)
        if (strcasecmp(t.first.c_str(), "DisableBatching") == 0) return strcasecmp(t.second.c_str(), "True") == 0;
    return false;
}

}  // namespace detail

bool programs_allow_batching(const gfx::Program* vs, const gfx::Program* ps) {
    // Merged draws renumber vertices and primitives: SV_VertexID and SV_PrimitiveID change, and
    // a program reading SV_InstanceID or a value we don't know is left alone too.
    if (!vs || !ps) return false;
    const uint32_t generated = gfx::kReadsVertexId | gfx::kReadsInstanceId | gfx::kReadsPrimitiveId | gfx::kReadsOtherSystemValue;
    return !(vs->system_values & generated) && !(ps->system_values & generated);
}

namespace detail {

// Bit 0: pure canonical_object_transform (no _Flip, bit-exact unity_ObjectToWorld).
// Bit 1: sprite extended CPU-transform batching: canonical_object_transform[_with_flip] (safe when
//        _Flip == (1, 1)) or canonical_mvp_transform[_with_flip] (glstate_matrix_mvp / unity_MatrixMVP
//        sole object-matrix dependency, drawn with identity world so MVP == VP).
// Not cached in a static pointer map because ProgramVariant addresses can be reused across Shader
// retirement/reload; Material::PassCache caches the result per material, validated by shader_id.
uint8_t programs_cpu_transform_flags(const ProgramVariant* vs, const ProgramVariant* ps) {
    if (!vs || !ps) return 0;
    const bool has_o2w_canon = vs->canonical_object_transform || vs->canonical_object_transform_with_flip;
    const bool has_mvp_canon = vs->canonical_mvp_transform || vs->canonical_mvp_transform_with_flip;
    if (!has_o2w_canon && !has_mvp_canon) return 0;
    const Builtins& b = builtins();
    auto read_count = [](const ProgramVariant* v, int32_t prop) {
        int n = 0;
        for (const CBLayout& cb : v->cbs)
            for (const CBParam& cp : cb.params)
                if (cp.prop == prop) ++n;
        return n;
    };
    auto reads = [&](const ProgramVariant* v, int32_t prop) { return read_count(v, prop) > 0; };
    const PairPrograms pp = pair_programs(*vs, *ps);
    if (!pp.vs) return 0;
    for (const gfx::ProgramInput& in : pp.vs->inputs)
        if (in.semantic == gfx::Semantic::Normal || in.semantic == gfx::Semantic::Tangent) return 0;

    if (has_o2w_canon) {
        bool ok = read_count(vs, b.object_to_world) == 1 && !reads(ps, b.object_to_world);
        for (int32_t id : {b.world_to_object, b.world_transform_params, b.matrix_mvp, b.matrix_mv, b.glstate_mvp,
                           b.glstate_mv})
            ok = ok && !reads(vs, id) && !reads(ps, id);
        if (ok) {
            if (vs->canonical_object_transform) return 3u;
            if (vs->canonical_object_transform_with_flip) return 2u;
        }
    }
    if (has_mvp_canon) {
        // Opt-in switch for pixel-snapped MVP shaders (reads _ScreenParams): reassociating
        // (VP * M) * p into VP * (M * p) can shift a vertex near a half-pixel boundary by 1 px.
        static const bool allow_mvp_snap = env_switch("RADICAL_SPRITE_BATCH_MVP_SNAP", false);
        bool ok = read_count(vs, b.glstate_mvp) == 1 && !reads(ps, b.glstate_mvp);
        if (!allow_mvp_snap && reads(vs, b.screen_params)) ok = false;
        for (int32_t id : {b.object_to_world, b.world_to_object, b.world_transform_params, b.matrix_mvp, b.matrix_mv,
                           b.glstate_mv})
            ok = ok && !reads(vs, id) && !reads(ps, id);
        if (ok) return 2u;
    }
    return 0;
}

bool programs_allow_cpu_transform(const ProgramVariant* vs, const ProgramVariant* ps) {
    return (programs_cpu_transform_flags(vs, ps) & 1u) != 0;
}

// A matrix whose world positions the CPU computes exactly as the GPU does (see above).
bool cpu_exact_matrix(const Matrix4& m) {
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++)
            if (r != c && m.at(r, c) != 0) return false;
    if (m.at(3, 0) != 0 || m.at(3, 1) != 0 || m.at(3, 2) != 0 || m.at(3, 3) != 1) return false;
    for (int i = 0; i < 3; i++)
        if (!std::isfinite(m.at(i, i)) || !std::isfinite(m.at(i, 3))) return false;
    return true;
}

bool cpu_affine_matrix(const Matrix4& m) {
    if (m.at(3, 0) != 0 || m.at(3, 1) != 0 || m.at(3, 2) != 0 || m.at(3, 3) != 1) return false;
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 4; c++)
            if (!std::isfinite(m.at(r, c))) return false;
    return true;
}

}  // namespace detail

namespace {

// float3 positions, all finite (an infinite one times a zero is NaN on the GPU).
bool cpu_exact_positions(const MeshBlob* pos) {
    if (!pos || pos->format != gfx::AttribFormat::Float32 || pos->dim != 3) return false;
    const float* f = reinterpret_cast<const float*>(pos->data());
    for (size_t i = 0, n = size_t(pos->count()) * 3; i < n; i++)
        if (!std::isfinite(f[i])) return false;
    return true;
}

// The submesh as the batcher reads it: triangles or quads from CPU data, small enough.
bool batchable_mesh(const Mesh* mesh, int submesh, uint32_t& vertices, uint32_t& indices) {
    if (!mesh || !mesh->has_cpu_data() || mesh->vertex_count() <= 0 || !mesh->has_channel(0)) return false;
    const MeshBlob* ib = mesh->indices(submesh);
    int topo = mesh->topology(submesh);
    if (!ib || (topo != 0 && topo != 2)) return false;
    vertices = uint32_t(mesh->vertex_count());
    indices = topo == 2 ? ib->count() / 4 * 6 : ib->count() / 3 * 3;
    return indices > 0 && vertices <= kMaxItemVertices;
}

bool same_layout(const Mesh* a, const Mesh* b) {
    for (int ch = 0; ch < Mesh::kChannels; ch++) {
        const MeshBlob *x = a->channel(ch), *y = b->channel(ch);
        if (!x != !y) return false;
        if (x && (x->format != y->format || x->dim != y->dim)) return false;
    }
    return true;
}

}  // namespace

namespace detail {

Ring g_ring[2] = {Ring{nullptr, RingSpace(kRingVertexBytes), 0, 1}, Ring{nullptr, RingSpace(kRingIndexBytes), 0, 1}};

}  // namespace detail

namespace {

struct DeviceFences final : RingFences {
    explicit DeviceFences(gfx::Device* d) : dev(d) {}
    uint64_t insert() override { return dev->insert_fence(); }
    bool done(uint64_t fence) override { return dev->fence_done(fence); }
    bool wait(uint64_t fence) override { return dev->fence_waitable(fence) && dev->wait_fence(fence); }
    gfx::Device* dev;
};

}  // namespace

namespace detail {

// Appends bytes to a ring buffer; returns their offset, or SIZE_MAX if there's no device.
size_t ring_write(gfx::BufferKind kind, const void* data, size_t bytes) {
    gfx::Device* dev = device();
    Ring& r = g_ring[int(kind)];
    const size_t cap = r.space.capacity();
    if (!dev || bytes > cap) return SIZE_MAX;
    DeviceFences fences(dev);
    const size_t want = (bytes + 15) & ~size_t(15);
    size_t off = r.buf ? r.space.place(want, fences) : RingSpace::kNoRoom;
    if (off == RingSpace::kNoRoom) {
        // Pending deferred passes may reference the current transient ring buffer.
        flush_opaque_forward_add_fast();
        flush_legacy_prepass();
        // A new buffer (the first, or the old one is full of what draws in flight read: the device frees it once they
        // are done).
        r.buf = dev->create_buffer(kind, cap, nullptr, gfx::BufferUsage::Static);
        r.space.reset();
        ++r.buffer_gen;
        ++r.epoch;
        if (!r.buf) return SIZE_MAX;
        off = r.space.place(want, fences);
        if (off == RingSpace::kNoRoom) return SIZE_MAX;
    }
    if (!dev->write_buffer(r.buf.get(), off, data, bytes)) return SIZE_MAX;
    return off;
}

// The rings are made at the first frame rendered, not at the first batch: on the Vita a ring's device memory (a kernel
// block of its own for the 4 MiB vertex ring, mapped for the GPU, and both cleared) took 68 ms, in whichever frame first
// batched (T2D: frame 393, in its attract sequence). The first frame is usually a loading one.
void make_rings(gfx::Device* dev) {
    static bool made = false;
    if (made || !dev || !batching_enabled()) return;
    made = true;
    for (int k = 0; k < 2; k++) {
        Ring& r = g_ring[k];
        if (r.buf) continue;
        r.buf = dev->create_buffer(gfx::BufferKind(k), r.space.capacity(), nullptr, gfx::BufferUsage::Static);
        r.space.reset();
        ++r.buffer_gen;
        ++r.epoch;
    }
}

// After the frame's present: the rings' ranges this frame wrote are fenced, and those the GPU is done with are free.
void rings_end_frame(gfx::Device* dev) {
    for (Ring& r : g_ring) ++r.epoch;
    if (!dev) return;
    DeviceFences fences(dev);
    for (Ring& r : g_ring)
        if (r.buf) r.space.end_frame(fences);
}

}  // namespace detail

namespace {

// Whether a pass's programs, as this draw selects them, bind the texture property `prop`.
bool pass_binds(const ShaderData& sd, const ShaderPass& pass, const std::vector<std::string>& kw, int32_t prop) {
    if (prop < 0 || pass.type != 0) return false;
    for (const StageProgram* sp : {&pass.vs, &pass.ps})
        if (const ProgramVariant* v = select_variant(sd, *sp, kw))
            for (const TexBinding& tb : v->textures)
                if (tb.prop == prop) return true;
    return false;
}

}  // namespace

namespace detail {

void release_item(Item& it) {
    if (it.sub.page >= 0) texture_pack::release(it.sub.page);
}

}  // namespace detail

namespace {

struct Batch {
    std::vector<Item*> items;
    PreparedPass prepared;  // the first item's, with an identity object matrix
    const ShaderData* shader = nullptr;
    const ShaderPass* pass = nullptr;
    bool same_matrix = true;    // every item has the first one's matrix, bit for bit
    bool cpu_exact = true;      // every item's world positions can be computed on the CPU exactly
    bool cpu_allowed = false;   // the pass's programs allow it
    uint32_t vertices = 0, indices = 0;
};

Props props_of(const Item& it, const ShaderData* sd) {
    const Queued& q = *it.q;
    return Props{q.has_props ? &q.props : nullptr, &q.material->props, sd, it.sub.prop >= 0 ? &it.sub : nullptr};
}

// Draws one queued item the plain way. A page copy of the mesh is drawn only by the passes that
// bind the substituted texture (each declared to read uv0 for that sample alone); every other pass
// draws the mesh as it is, so whatever it reads uv0 for sees the mesh's own values.
void draw_item(Item& it) {
    Queued& q = *it.q;
    const ShaderData& sd = *q.material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub) return;
    Mesh* source = it.source ? it.source : it.mesh;
    MeshCall page_mc, source_mc;
    const bool copied = it.mesh != source;
    const bool page_ok = mesh_geometry(it.mesh, q.submesh, page_mc);
    const bool source_ok = copied ? mesh_geometry(source, q.submesh, source_mc) : page_ok;
    Props p = props_of(it, &sd);
    DrawEnv env = make_env(q.matrix);
    for (const ShaderPass& pass : sub->passes) {
        if (!pass_drawn_by_camera(pass)) continue;
        const bool to_page = !copied || pass_binds(sd, pass, q.material->keywords, it.sub.prop);
        if (to_page ? !page_ok : !source_ok) continue;
        if (light_mode_of(pass) == LightMode::ForwardBase) {
            draw_pass_lit(q.material, sd, *sub, pass, p, q.material->keywords, env,
                          to_page ? page_mc.call : source_mc.call);
            continue;
        }
        draw_pass(sd, pass, p, q.material->keywords, env, to_page ? page_mc.call : source_mc.call);
    }
}

std::vector<uint8_t> g_batch_vertices;
std::vector<uint16_t> g_batch_indices;

bool draw_batch(Batch& b) {
    const Mesh* first = b.items[0]->mesh;
    // One stream per channel, each item's vertices after the last's: the layout every item
    // draws with on its own, so the input layout and the vertex fetch are the same.
    struct Stream {
        int ch;
        const MeshBlob* blob;
        size_t offset, stride;
    } streams[Mesh::kChannels];
    int n = 0;
    size_t bytes = 0;
    for (int ch = 0; ch < Mesh::kChannels; ch++) {
        const MeshBlob* blob = first->channel(ch);
        if (!blob || !blob->size) continue;
        size_t stride = mesh_gpu_stride(blob);
        streams[n++] = {ch, blob, bytes, stride};
        bytes += (size_t(b.vertices) * stride + 15) & ~size_t(15);
    }
    g_batch_vertices.assign(bytes, 0);
    g_batch_indices.clear();
    g_batch_indices.reserve(b.indices);
    uint32_t base = 0;
    for (Item* it : b.items) {
        const Queued* q = it->q;
        const Mesh* m = it->mesh;
        uint32_t vc = uint32_t(m->vertex_count());
        for (int s = 0; s < n; s++) {
            const MeshBlob* blob = m->channel(streams[s].ch);
            const size_t es = blob->element_bytes();
            const size_t stride = streams[s].stride;
            const uint8_t* src = blob->data();
            uint8_t* dst = &g_batch_vertices[streams[s].offset + size_t(base) * stride];
            if (streams[s].ch == 0 && !b.same_matrix) {
                const Matrix4& w = q->matrix;
                const float w00 = w.at(0, 0), w11 = w.at(1, 1), w22 = w.at(2, 2);
                const float w03 = w.at(0, 3), w13 = w.at(1, 3), w23 = w.at(2, 3);
                for (uint32_t v = 0; v < vc; v++) {
                    float sp[3];
                    std::memcpy(sp, src + size_t(v) * es, sizeof(sp));
                    // As the vertex program does: the product rounded, then the add (this file is
                    // built with -ffp-contract=off, so the compiler doesn't fuse them).
                    const float x = sp[0] * w00, y = sp[1] * w11, z = sp[2] * w22;
                    const float dp[3] = {x + w03, y + w13, z + w23};
                    std::memcpy(dst + size_t(v) * stride, dp, sizeof(dp));
                }
            } else if (stride == es) {
                std::memcpy(dst, src, size_t(vc) * es);
            } else {
                for (uint32_t v = 0; v < vc; v++) std::memcpy(dst + size_t(v) * stride, src + size_t(v) * es, es);
            }
        }
        const MeshBlob* ib = m->indices(q->submesh);
        int32_t bv = m->base_vertex(q->submesh);
        auto idx = [&](size_t i) {
            uint32_t v = ib->format == gfx::AttribFormat::UInt32 ? reinterpret_cast<const uint32_t*>(ib->data())[i]
                                                                 : reinterpret_cast<const uint16_t*>(ib->data())[i];
            return uint16_t(int64_t(v) + bv + base);
        };
        if (m->topology(q->submesh) == 2) {
            for (size_t i = 0; i + 3 < ib->count(); i += 4)
                for (size_t k : {0, 1, 2, 0, 2, 3}) g_batch_indices.push_back(idx(i + k));
        } else {
            for (size_t i = 0, n3 = ib->count() / 3 * 3; i < n3; i++) g_batch_indices.push_back(idx(i));
        }
        base += vc;
    }
    size_t voff = ring_write(gfx::BufferKind::Vertex, g_batch_vertices.data(), g_batch_vertices.size());
    size_t ioff = ring_write(gfx::BufferKind::Index, g_batch_indices.data(), g_batch_indices.size() * 2);
    if (voff == SIZE_MAX || ioff == SIZE_MAX) return false;
    MeshCall mc;
    gfx::DrawCall& c = mc.call;
    for (int s = 0; s < n; s++) {
        gfx::VertexAttrib& a = mc.attribs[s];
        a.semantic = mesh_channel_semantic(streams[s].ch, a.index);
        a.format = streams[s].blob->format;
        a.dim = streams[s].blob->dim;
        a.stream = uint8_t(s);
        a.offset = 0;
        c.streams[s] = {g_ring[0].buf.get(), uint32_t(streams[s].stride), uint32_t(voff + streams[s].offset)};
    }
    c.attribs = mc.attribs;
    c.attrib_count = n;
    c.stream_count = n;
    c.index_buffer = g_ring[1].buf.get();
    c.index32 = false;
    c.index_count = uint32_t(g_batch_indices.size());
    c.first_index = uint32_t(ioff / 2);
    c.base_vertex = 0;
    c.topology = gfx::Topology::Triangles;
    if (b.same_matrix) {
        // Drawn with the items' own matrix: prepared again with it.
        Queued& q = *b.items[0]->q;
        Props p = props_of(*b.items[0], b.shader);
        static PreparedPass pp;
        ScopedPendingPass pin_pp(&pp);
        if (!prepare_pass(*b.shader, *b.pass, p, q.material->keywords, make_env(q.matrix), pp)) {
            pp.clear();
            return false;
        }
        submit_pass(pp, c);
        pp.clear();
    } else {
        submit_pass(b.prepared, c);
    }
    render_counters().batches++;
    render_counters().batched_draws += b.items.size();
    return true;
}

// Draws the batch, then lets go of the pages its items pinned: the device has what it needs.
void flush_batch(Batch& b) {
    if (b.items.size() == 1) draw_item(*b.items[0]);
    else if (b.items.size() > 1 && !draw_batch(b))
        for (Item* it : b.items) draw_item(*it);
    for (Item* it : b.items) release_item(*it);
    b.items.clear();
    b.prepared.clear();
}

}  // namespace

namespace detail {

// The camera's share of the queue, each draw resolved for it (a texture pack's substitution
// included) when the camera draws, as Unity reads a material's textures then.
std::vector<Item> resolve_queue(Camera* cam) {
    std::vector<Item> items;
    if (!cam || cam->is_destroyed()) return items;
    for (Queued& q : g_queue) {
        if (q.camera) {
            if (q.camera->is_destroyed() || q.camera != cam) continue;
        } else if (!((cam->culling_mask >> (q.layer & 31)) & 1u)) {
            continue;
        }
        if (!q.material || q.material->is_destroyed() || !q.material->shader ||
            q.material->shader->is_destroyed() || !q.material->shader->data)
            continue;
        if (!q.quad_data && (!q.mesh || q.mesh->is_destroyed())) continue;
        Item it;
        it.q = &q;
        if (q.quad_data) {
            if (q.quad_stand_in && q.quad_stand_in->is_destroyed()) q.quad_stand_in = nullptr;
            it.stand_in = q.quad_stand_in;
            if (q.quad_page >= 0 || q.quad_independent) {
                it.sub.prop = builtins().main_tex;
                it.sub.page = q.quad_page;
                it.sub.sampler = q.quad_sampler;
                it.sub.independent = q.quad_independent;
            }
            items.push_back(std::move(it));
            continue;
        }
        it.mesh = it.source = q.mesh;
        // Here, not at DrawMesh: a material's own texture is read when the camera draws, as in Unity.
        if (texture_pack::active())
            resolve_pack(q.mesh, q.submesh, *q.material->shader->data, -1, q.material->keywords,
                         Props{q.has_props ? &q.props : nullptr, &q.material->props, q.material->shader->data.get()}, it);
        items.push_back(std::move(it));
    }
    return items;
}

}  // namespace detail

namespace {

void draw_quad_run(Item& it, const DrawEnv& identity_env) {
    Queued& q = *it.q;
    const ShaderData& sd = *q.material->shader->data;
    const SubShader* sub = sd.active();
    if (!sub || !q.quad_data || q.quad_vert_count == 0 || q.quad_idx_count == 0) return;
    const bool had_page = it.sub.page >= 0;
    if (had_page) acquire_item(it, nullptr);
    const bool using_page = had_page && it.sub.page >= 0 && it.sub.gpu != nullptr;

    const QuadVertex* verts = &q.quad_data->vertices[q.quad_first_vert];
    std::vector<QuadVertex> unscaled;
    if (had_page && !using_page && (q.quad_ku != 1.0f || q.quad_kv != 1.0f)) {
        // Rare OOM/bad-page fallback: restore original source UVs for the stand-in's decoded source.
        unscaled.assign(verts, verts + q.quad_vert_count);
        const float inv_u = 1.0f / q.quad_ku, inv_v = 1.0f / q.quad_kv;
        for (QuadVertex& v : unscaled) {
            v.uv[0] *= inv_u;
            v.uv[1] *= inv_v;
        }
        verts = unscaled.data();
    }
    const size_t voff = ring_write(gfx::BufferKind::Vertex, verts, size_t(q.quad_vert_count) * sizeof(QuadVertex));
    const size_t ioff =
        ring_write(gfx::BufferKind::Index, &q.quad_data->indices[q.quad_first_idx], size_t(q.quad_idx_count) * 2);
    if (voff != SIZE_MAX && ioff != SIZE_MAX) {
        static const gfx::VertexAttrib attribs[2] = {
            {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0},
            {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 0, 12},
        };
        gfx::DrawCall c;
        c.attribs = attribs;
        c.attrib_count = 2;
        c.streams[0] = {g_ring[0].buf.get(), uint32_t(sizeof(QuadVertex)), uint32_t(voff)};
        c.stream_count = 1;
        c.index_buffer = g_ring[1].buf.get();
        c.index32 = false;
        c.index_count = q.quad_idx_count;
        c.first_index = uint32_t(ioff / 2);
        c.base_vertex = 0;
        c.topology = gfx::Topology::Triangles;
        Props p = props_of(it, &sd);
        for (const ShaderPass& pass : sub->passes) {
            if (!pass_drawn_by_camera(pass)) continue;
            if (light_mode_of(pass) == LightMode::ForwardBase) {
                draw_pass_lit(q.material, sd, *sub, pass, p, q.material->keywords, identity_env, c);
                continue;
            }
            draw_pass(sd, pass, p, q.material->keywords, identity_env, c);
        }
    }
    release_item(it);
}

// A queued mesh's world bounds, for the point and spot lights that may reach it.
void queued_bounds(const void* ctx, Vector3& center, Vector3& extents) {
    const Queued& q = *static_cast<const Queued*>(ctx);
    const Mesh* mesh = q.mesh;
    if (!mesh || mesh->is_destroyed()) {
        center = {q.matrix.m[12], q.matrix.m[13], q.matrix.m[14]};
        extents = {0, 0, 0};
        return;
    }
    const Matrix4& m = q.matrix;
    const Vector3 lc = mesh->center, le = mesh->extents;
    center = m.point(lc);
    extents = {std::fabs(m.m[0]) * le.x + std::fabs(m.m[4]) * le.y + std::fabs(m.m[8]) * le.z,
               std::fabs(m.m[1]) * le.x + std::fabs(m.m[5]) * le.y + std::fabs(m.m[9]) * le.z,
               std::fabs(m.m[2]) * le.x + std::fabs(m.m[6]) * le.y + std::fabs(m.m[10]) * le.z};
}

}  // namespace

namespace detail {

void draw_items(Camera* cam, std::vector<Item>& items) {
    if (items.empty()) return;
    // Each queued item is lit by its layer and bounds (Graphics.DrawMesh's layer).
    LightTarget target;
    ScopedLightTarget scoped_target(&target);
    Vector3 cam_pos{0, 0, 0}, fwd{0, 0, 1};
    if (Transform* t = cam->game_object ? cam->game_object->transform() : nullptr) {
        cam_pos = t->position();
        fwd = rotate(t->rotation(), Vector3{0, 0, 1});
    }
    struct Key {
        Item* it;
        int queue;
        float dist;
    };
    std::vector<Key> keys;
    for (Item& it : items) {
        // The queued mesh's bounds, not a page copy's.
        Vector3 c = it.q->quad_data ? Vector3{0, 0, it.q->quad_sort_z} : it.q->matrix.point(it.q->mesh->center);
        Vector3 d{c.x - cam_pos.x, c.y - cam_pos.y, c.z - cam_pos.z};
        float dist = cam->orthographic ? d.x * fwd.x + d.y * fwd.y + d.z * fwd.z : std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
        keys.push_back({&it, it.q->material->queue(), dist});
    }
    // Queue order; transparent (above 2500) back to front; ties keep call order.
    std::stable_sort(keys.begin(), keys.end(), [](const Key& a, const Key& b) {
        if (a.queue != b.queue) return a.queue < b.queue;
        if (a.queue > 2500 && a.dist != b.dist) return a.dist > b.dist;
        return false;
    });
    if (cam->rendering_path == Camera::DeferredLighting && !cam->orthographic) {
        // In Legacy Deferred, opaque deferred draws precede forward-only opaque draws, grouped
        // by receiver light signature so shared light sets resolve in one pass.
        size_t opaque_end = 0;
        while (opaque_end < keys.size() && keys[opaque_end].queue <= 2500) ++opaque_end;
        if (opaque_end > 1) {
            std::vector<uint64_t> group_sigs;
            std::vector<uint32_t> item_group(opaque_end);
            bool has_deferred = false;
            bool needs_reorder = false;
            uint32_t max_seen = 0;
            for (size_t i = 0; i < opaque_end; ++i) {
                const Queued& q = *keys[i].it->q;
                uint32_t g = UINT32_MAX;
                if (!q.quad_data && q.cast_shadows != 3 && material_uses_legacy_prepass(q.material)) {
                    has_deferred = true;
                    const uint64_t sig = prepass_light_signature(
                        q.layer, 1u, q.receive_shadows,
                        g_legacy_shadow.light, g_legacy_spot_shadow.light,
                        g_legacy_point_shadows.lights, g_legacy_point_shadows.count);
                    g = uint32_t(group_sigs.size());
                    for (size_t s = 0; s < group_sigs.size(); ++s) {
                        if (group_sigs[s] == sig) {
                            g = uint32_t(s);
                            break;
                        }
                    }
                    if (g == group_sigs.size()) group_sigs.push_back(sig);
                }
                item_group[i] = g;
                if (g < max_seen) needs_reorder = true;
                else max_seen = g;
            }
            if (has_deferred && needs_reorder) {
                const uint32_t forward_bucket = uint32_t(group_sigs.size());
                std::vector<uint32_t> offsets(forward_bucket + 1, 0);
                for (size_t i = 0; i < opaque_end; ++i) {
                    const uint32_t b = item_group[i] == UINT32_MAX ? forward_bucket : item_group[i];
                    item_group[i] = b;
                    offsets[b]++;
                }
                uint32_t pos = 0;
                for (uint32_t& c : offsets) {
                    const uint32_t n = c;
                    c = pos;
                    pos += n;
                }
                std::vector<Key> reordered(opaque_end);
                for (size_t i = 0; i < opaque_end; ++i) reordered[offsets[item_group[i]]++] = keys[i];
                std::copy(reordered.begin(), reordered.end(), keys.begin());
            }
        }
    }
    // In sorted order, merging what can be merged (see "batching" above).
    static Batch batch;
    static PreparedPass cand;
    const bool batching = batching_enabled();
    const DrawEnv identity_env = make_env(Matrix4::identity());
    batch.items.clear();
    batch.prepared.clear();
    cand.clear();
    ScopedPendingPass pin_batch(&batch.prepared);
    ScopedPendingPass pin_cand(&cand);
    for (const Key& k : keys) {
        cand.clear();
        Item& it = *k.it;
        Queued& q = *it.q;
        if (q.cast_shadows == 3 && cam->rendering_path == Camera::DeferredLighting && !cam->orthographic) continue;
        target.receive_shadows = q.receive_shadows;
        target.layer = q.layer;
        target.bounds = q.quad_data ? nullptr : &queued_bounds;
        target.ctx = &q;
        if (q.quad_data) {
            flush_legacy_prepass();
            flush_batch(batch);
            draw_quad_run(it, identity_env);
            continue;
        }
        const ShaderData& sd = *q.material->shader->data;
        const SubShader* sub = sd.active();
        if (!sub) continue;
        // A draw to another page than the pending batch's can't join it: the batch goes first, so
        // only one batch's page is pinned while this one's loads.
        if (it.sub.page >= 0 && !batch.items.empty() && batch.items[0]->sub.page != it.sub.page) flush_batch(batch);
        acquire_item(it, q.mesh);
        const ShaderPass* only = nullptr;
        int passes = 0;
        for (const ShaderPass& pass : sub->passes)
            if (pass_drawn_by_camera(pass)) {
                passes++;
                only = &pass;
            }
        // Mixed shaders may also have forward-only depth passes. Select the
        // deferred pair before batching any of those passes, preserving UVs.
        if (cam->rendering_path == Camera::DeferredLighting && !cam->orthographic && q.material->queue() <= 2500 &&
            std::any_of(sub->passes.begin(), sub->passes.end(), [](const ShaderPass& pass) {
                return pass.type == 0 && light_mode_of(pass) == LightMode::PrePassBase;
            })) {
            flush_batch(batch);
            submit_mesh_draw(q.mesh, q.submesh, q.matrix, q.material, q.has_props ? &q.props : nullptr);
            release_item(it);
            continue;
        }
        flush_legacy_prepass();
        uint32_t vc = 0, ic = 0;
        if (!batching || passes != 1 || pass_drawn_lit(q.material, sd, *sub, *only, q.material->keywords) ||
            subshader_disables_batching(*sub) || !batchable_mesh(it.mesh, q.submesh, vc, ic)) {
            flush_batch(batch);
            draw_item(it);
            release_item(it);
            continue;
        }
        Props p = props_of(it, &sd);
        if (!prepare_pass(sd, *only, p, q.material->keywords, identity_env, cand)) {  // draws nothing
            cand.clear();
            release_item(it);
            continue;
        }
        if (!programs_allow_batching(cand.programs.vs, cand.programs.ps)) {
            cand.clear();
            flush_batch(batch);
            draw_item(it);
            release_item(it);
            continue;
        }
        if (cand.state.cull != 0 || cand.state.stencil.enabled) {
            cand.state.front_ccw = identity_env.into_texture ^ (matrix_det3(q.matrix) < 0.0f);
        }
        bool exact = cpu_exact_matrix(q.matrix) && cpu_exact_positions(it.mesh->channel(0));
        if (!batch.items.empty()) {
            Item& f = *batch.items[0];
            bool same = batch.same_matrix && f.q->matrix.bit_equals(q.matrix);
            bool fits = batch.vertices + vc <= kMaxBatchVertices && same_layout(f.mesh, it.mesh) && batch.shader == &sd &&
                        batch.pass == only && same_pass(batch.prepared, cand);
            if (fits && (same || (batch.cpu_allowed && batch.cpu_exact && exact))) {
                batch.items.push_back(&it);
                batch.same_matrix = same;
                batch.cpu_exact = batch.cpu_exact && exact;
                batch.vertices += vc;
                batch.indices += ic;
                continue;
            }
            flush_batch(batch);
        }
        batch.items.push_back(&it);
        std::swap(batch.prepared, cand);
        batch.shader = &sd;
        batch.pass = only;
        batch.same_matrix = true;
        batch.cpu_exact = exact;
        batch.cpu_allowed = programs_allow_cpu_transform(batch.prepared.vs, batch.prepared.ps);
        batch.vertices = vc;
        batch.indices = ic;
    }
    cand.clear();
    flush_legacy_prepass();
    flush_batch(batch);
}

}  // namespace detail

}  // namespace radical::render
