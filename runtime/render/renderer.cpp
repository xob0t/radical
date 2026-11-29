#include "render/renderer.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>

#include "core/log.h"
#include "player/player.h"
#include "render/formats.h"
#include "render/material.h"
#include "scripting/icalls.h"

namespace radical::render {

namespace {

// --- state ---------------------------------------------------------------------------------

struct MatrixState {
    Matrix4 view = Matrix4::identity();
    Matrix4 proj = Matrix4::identity();  // GL-style
    Matrix4 world = Matrix4::identity();
};

MatrixState g_gl;
std::vector<MatrixState> g_gl_stack;
RenderTexture* g_active = nullptr;
Camera* g_current = nullptr;
int g_frame = 0;
bool g_target_is_texture = false;
int g_target_w = 0, g_target_h = 0;

struct PassSnapshot {
    bool valid = false;
    std::shared_ptr<ShaderData> shader;
    int pass = 0;
    PropertySheet props;
    std::vector<std::string> keywords;
};
PassSnapshot g_pass;

struct Queued {
    Mesh* mesh;
    int submesh;
    Matrix4 matrix;
    Material* material;
    int layer;
    Camera* camera;
    PropertySheet props;
    bool has_props;
    uint64_t order;
};
std::vector<Queued> g_queue;
uint64_t g_queue_order = 0;

std::vector<RenderTexture*> g_temporaries;

// Property ids of the values the engine fills.
struct Builtins {
    int32_t object_to_world, world_to_object, matrix_vp, matrix_v, matrix_inv_v, matrix_p, matrix_mvp, matrix_mv,
        world_transform_params, time, sin_time, cos_time, delta_time, projection_params, screen_params, zbuffer_params,
        ortho_params, camera_pos, camera_projection, camera_inv_projection, color_space_double, lod_fade, main_tex,
        glstate_mvp, glstate_mv;
    Builtins() {
        object_to_world = property_id("unity_ObjectToWorld");
        world_to_object = property_id("unity_WorldToObject");
        matrix_vp = property_id("unity_MatrixVP");
        matrix_v = property_id("unity_MatrixV");
        matrix_inv_v = property_id("unity_MatrixInvV");
        matrix_p = property_id("glstate_matrix_projection");
        matrix_mvp = property_id("unity_MatrixMVP");
        matrix_mv = property_id("unity_MatrixMV");
        glstate_mvp = property_id("glstate_matrix_mvp");
        glstate_mv = property_id("glstate_matrix_modelview0");
        world_transform_params = property_id("unity_WorldTransformParams");
        time = property_id("_Time");
        sin_time = property_id("_SinTime");
        cos_time = property_id("_CosTime");
        delta_time = property_id("unity_DeltaTime");
        projection_params = property_id("_ProjectionParams");
        screen_params = property_id("_ScreenParams");
        zbuffer_params = property_id("_ZBufferParams");
        ortho_params = property_id("unity_OrthoParams");
        camera_pos = property_id("_WorldSpaceCameraPos");
        camera_projection = property_id("unity_CameraProjection");
        camera_inv_projection = property_id("unity_CameraInvProjection");
        color_space_double = property_id("unity_ColorSpaceDouble");
        lod_fade = property_id("unity_LODFade");
        main_tex = property_id("_MainTex");
    }
};
const Builtins& builtins() {
    static Builtins b;
    return b;
}

// "_MainTex_ST" and friends: values derived from a texture property.
struct Derived {
    enum Kind { None, ST, TexelSize, HDR } kind = None;
    int32_t base = -1;
};
const Derived& derived(int32_t id) {
    static std::unordered_map<int32_t, Derived> cache;
    auto it = cache.find(id);
    if (it != cache.end()) return it->second;
    Derived d;
    const std::string& n = property_name(id);
    auto ends = [&](const char* s) {
        size_t l = std::strlen(s);
        return n.size() > l && n.compare(n.size() - l, l, s) == 0;
    };
    if (ends("_ST")) d = {Derived::ST, property_id(n.substr(0, n.size() - 3))};
    else if (ends("_TexelSize")) d = {Derived::TexelSize, property_id(n.substr(0, n.size() - 10))};
    else if (ends("_HDR")) d = {Derived::HDR, property_id(n.substr(0, n.size() - 4))};
    return cache.emplace(id, d).first->second;
}

struct Props {
    const PropertySheet* mpb = nullptr;
    const PropertySheet* material = nullptr;
    const ShaderData* shader = nullptr;
};

const PropValue* lookup(int32_t id, const Props& p) {
    if (p.mpb)
        if (const PropValue* v = p.mpb->find(id)) return v;
    if (p.material)
        if (const PropValue* v = p.material->find(id)) return v;
    return global_properties().find(id);
}

struct DrawEnv {
    Matrix4 world, view, proj_gpu, proj_gl, vp;
    bool into_texture = false;
    int target_w = 0, target_h = 0;
    const Camera* camera = nullptr;
};

DrawEnv make_env(const Matrix4& world) {
    DrawEnv e;
    e.world = world;
    e.view = g_gl.view;
    e.proj_gl = g_gl.proj;
    e.into_texture = g_target_is_texture;
    e.proj_gpu = gpu_projection(g_gl.proj, e.into_texture);
    e.vp = e.proj_gpu * e.view;
    e.target_w = g_target_w;
    e.target_h = g_target_h;
    e.camera = g_current;
    return e;
}

bool builtin_value(int32_t id, const DrawEnv& e, float out[16]) {
    const Builtins& b = builtins();
    auto mat = [&](const Matrix4& m) {
        std::memcpy(out, m.m, 64);
        return true;
    };
    auto vec = [&](float x, float y, float z, float w) {
        out[0] = x;
        out[1] = y;
        out[2] = z;
        out[3] = w;
        return true;
    };
    float t = float(player::state.time), dt = player::state.delta_time;
    float n = e.camera ? e.camera->near_clip : 0.3f, f = e.camera ? e.camera->far_clip : 1000.0f;
    if (id == b.object_to_world) return mat(e.world);
    if (id == b.world_to_object) return mat(e.world.inverse());
    if (id == b.matrix_vp) return mat(e.vp);
    if (id == b.matrix_v) return mat(e.view);
    if (id == b.matrix_inv_v) return mat(e.view.inverse());
    if (id == b.matrix_p) return mat(e.proj_gpu);
    if (id == b.matrix_mvp || id == b.glstate_mvp) return mat(e.vp * e.world);
    if (id == b.matrix_mv || id == b.glstate_mv) return mat(e.view * e.world);
    if (id == b.camera_projection) return mat(e.proj_gl);
    if (id == b.camera_inv_projection) return mat(e.proj_gl.inverse());
    if (id == b.world_transform_params) return vec(0, 0, 0, 1);
    if (id == b.time) return vec(t / 20, t, t * 2, t * 3);
    if (id == b.sin_time) return vec(std::sin(t / 8), std::sin(t / 4), std::sin(t / 2), std::sin(t));
    if (id == b.cos_time) return vec(std::cos(t / 8), std::cos(t / 4), std::cos(t / 2), std::cos(t));
    if (id == b.delta_time) return vec(dt, dt > 0 ? 1 / dt : 0, dt, dt > 0 ? 1 / dt : 0);
    if (id == b.projection_params) return vec(e.into_texture ? -1.0f : 1.0f, n, f, 1 / f);
    if (id == b.screen_params) {
        float w = float(e.target_w), h = float(e.target_h);
        return vec(w, h, 1 + 1 / w, 1 + 1 / h);
    }
    if (id == b.zbuffer_params) {
        float x = -1 + f / n;  // reversed Z
        return vec(x, 1, x / f, 1 / f);
    }
    if (id == b.ortho_params) {
        float size = e.camera ? e.camera->orthographic_size : 1;
        float aspect = e.target_h ? float(e.target_w) / float(e.target_h) : 1;
        return vec(size * aspect, size, 0, e.camera && e.camera->orthographic ? 1.0f : 0.0f);
    }
    if (id == b.camera_pos) {
        Vector3 p{0, 0, 0};
        if (e.camera && e.camera->game_object && e.camera->game_object->transform())
            p = e.camera->game_object->transform()->position();
        return vec(p.x, p.y, p.z, 1);
    }
    if (id == b.color_space_double) return vec(2, 2, 2, 2);  // gamma colour space
    return false;
}

Texture* texture_of(int32_t id, const Props& p) {
    const PropValue* v = lookup(id, p);
    return v && v->type == PropValue::Type::Texture ? v->texture : nullptr;
}

void write_param(const CBParam& cp, const DrawEnv& e, const Props& p, uint8_t* buf, size_t size) {
    if (cp.offset < 0 || size_t(cp.offset) >= size) return;
    uint8_t* dst = buf + cp.offset;
    size_t room = size - size_t(cp.offset);
    float v[16] = {};
    bool have = false;
    const PropValue* pv = nullptr;
    if (builtin_value(cp.prop, e, v)) {
        have = true;
    } else if ((pv = lookup(cp.prop, p))) {
        if (pv->type == PropValue::Type::Array) {
            size_t elems = std::max(1, cp.array_size);
            size_t per = cp.matrix ? 16 : 4;
            size_t n = std::min(pv->array.size() / per, elems);
            for (size_t i = 0; i < n; i++) {
                size_t off = i * (cp.matrix ? 64 : 16);
                if (off >= room) break;
                std::memcpy(dst + off, &pv->array[i * per], std::min(per * 4, room - off));
            }
            return;
        }
        if (pv->type == PropValue::Type::Texture) return;
        std::memcpy(v, pv->v, 64);
        have = true;
    } else {
        const Derived& d = derived(cp.prop);
        if (d.kind != Derived::None) {
            const PropValue* base = lookup(d.base, p);
            Texture* t = base && base->type == PropValue::Type::Texture ? base->texture : nullptr;
            if (d.kind == Derived::ST) {
                if (base) std::memcpy(v, base->st, 16);
                else v[0] = v[1] = 1;
            } else if (d.kind == Derived::TexelSize) {
                float w = t ? float(t->width) : 4, h = t ? float(t->height) : 4;
                v[0] = 1 / w;
                v[1] = 1 / h;
                v[2] = w;
                v[3] = h;
            } else {
                v[0] = v[1] = 1;
            }
            have = true;
        }
    }
    if (!have) return;  // zero, as an unset property
    size_t bytes = cp.matrix ? size_t(cp.columns) * 16 : size_t(std::clamp(cp.rows, 1, 4)) * 4;
    if (cp.matrix && cp.columns <= 0) bytes = 64;
    bytes = std::min({bytes, room, size_t(64)});
    if (cp.type == 1 || cp.type == 5 || cp.type == 2) {  // int, uint, bool: integer bits
        int32_t iv[16];
        for (int i = 0; i < 16; i++) iv[i] = int32_t(v[i]);
        std::memcpy(dst, iv, bytes);
    } else {
        std::memcpy(dst, v, bytes);
    }
}

float state_float(const StateValue& sv, const Props& p) {
    if (sv.prop >= 0)
        if (const PropValue* v = lookup(sv.prop, p)) return v->v[0];
    return sv.value;
}

gfx::PipelineState resolve_state(const PassState& s, const Props& p, bool into_texture) {
    gfx::PipelineState st;
    auto u8 = [&](const StateValue& sv) { return uint8_t(std::lround(state_float(sv, p))); };
    st.blend.src = u8(s.src);
    st.blend.dst = u8(s.dst);
    st.blend.src_alpha = u8(s.src_alpha);
    st.blend.dst_alpha = u8(s.dst_alpha);
    st.blend.op = u8(s.op);
    st.blend.op_alpha = u8(s.op_alpha);
    st.blend.write_mask = u8(s.col_mask);
    uint8_t zt = u8(s.ztest);
    // Reversed Z: the comparisons turn around.
    switch (zt) {
        case 2: zt = 5; break;
        case 4: zt = 7; break;
        case 5: zt = 2; break;
        case 7: zt = 4; break;
    }
    st.ztest = zt;
    st.zwrite = u8(s.zwrite) != 0;
    st.cull = u8(s.cull);
    st.depth_clip = u8(s.zclip) != 0;
    st.offset_factor = state_float(s.offset_factor, p);
    st.offset_units = state_float(s.offset_units, p);
    st.front_ccw = into_texture;
    return st;
}

gfx::Texture* default_for(const ShaderData* sd, int32_t prop) {
    if (sd)
        if (const ShaderProperty* p = sd->property(prop)) return default_texture(p->default_texture);
    return default_texture("gray");
}

void bind_stage(gfx::Device* dev, gfx::Stage stage, const ProgramVariant& v, const DrawEnv& e, const Props& p) {
    std::vector<uint8_t> buf;
    for (const CBLayout& cb : v.cbs) {
        if (cb.slot < 0 || cb.size <= 0) continue;
        buf.assign(size_t(cb.size), 0);
        for (const CBParam& cp : cb.params) write_param(cp, e, p, buf.data(), buf.size());
        dev->set_constants(stage, cb.slot, buf.data(), buf.size());
    }
    for (const TexBinding& tb : v.textures) {
        Texture* t = texture_of(tb.prop, p);
        gfx::Texture* g = t ? t->gpu() : nullptr;
        if (!g) g = default_for(p.shader, tb.prop);
        dev->set_texture(stage, tb.slot, g);
        if (tb.sampler_slot >= 0) dev->set_sampler(stage, tb.sampler_slot, t ? t->sampler() : gfx::Sampler());
    }
    for (const InlineSampler& is : v.samplers) {
        gfx::Sampler s;
        uint32_t filt = is.flags & 3;
        s.filter = filt == 0 ? gfx::Filter::Point : filt == 1 ? gfx::Filter::Bilinear : gfx::Filter::Trilinear;
        s.wrap_u = gfx::Wrap((is.flags >> 2) & 3);
        s.wrap_v = gfx::Wrap((is.flags >> 4) & 3);
        dev->set_sampler(stage, is.slot, s);
    }
}

// Draws geometry with one pass. `geometry` has the vertex/index part of the call filled.
void draw_pass(const ShaderData& sd, const ShaderPass& pass, const Props& props, const std::vector<std::string>& keywords,
               const DrawEnv& env, gfx::DrawCall geometry) {
    gfx::Device* dev = device();
    if (!dev || pass.type != 0) return;
    const ProgramVariant* vs = select_variant(sd, pass.vs, keywords);
    const ProgramVariant* ps = select_variant(sd, pass.ps, keywords);
    if (!vs || !ps || !vs->program || !ps->program) return;
    bind_stage(dev, gfx::Stage::Vertex, *vs, env, props);
    bind_stage(dev, gfx::Stage::Fragment, *ps, env, props);
    geometry.vs = vs->program.get();
    geometry.ps = ps->program.get();
    geometry.state = resolve_state(pass.state, props, env.into_texture);
    dev->draw(geometry);
}

bool pass_drawn_by_camera(const ShaderPass& p) {
    for (auto& t : p.tags)
        if (_stricmp(t.first.c_str(), "LightMode") == 0) {
            const std::string& m = t.second;
            return _stricmp(m.c_str(), "Always") == 0 || _stricmp(m.c_str(), "ForwardBase") == 0 ||
                   _stricmp(m.c_str(), "SRPDefaultUnlit") == 0;
        }
    return true;
}

bool mesh_geometry(Mesh* mesh, int submesh, gfx::DrawCall& c) {
    if (!mesh || !mesh->upload()) return false;
    if (submesh < 0 || size_t(submesh) >= mesh->submeshes.size()) return false;
    const Mesh::SubMesh& s = mesh->submeshes[size_t(submesh)];
    if (!s.index_count || !mesh->ib) return false;
    c.attribs = mesh->attribs.data();
    c.attrib_count = int(mesh->attribs.size());
    c.streams[0] = {mesh->vb.get(), mesh->stride, 0};
    c.stream_count = 1;
    c.index_buffer = mesh->ib.get();
    c.index32 = mesh->index32;
    c.index_count = s.index_count;
    c.first_index = s.first_index;
    c.base_vertex = s.base_vertex;
    switch (s.topology) {
        case 3: c.topology = gfx::Topology::Lines; break;
        case 4: c.topology = gfx::Topology::LineStrip; break;
        case 5: c.topology = gfx::Topology::Points; break;
        default: c.topology = gfx::Topology::Triangles;
    }
    return true;
}

void bind_device_target(RenderTexture* rt) {
    gfx::Device* dev = device();
    if (!dev) return;
    if (rt) {
        if (!rt->created()) rt->create();
        dev->set_render_target(rt->color.get(), rt->depth.get());
        g_target_is_texture = true;
    } else {
        dev->set_render_target(nullptr, nullptr);
        g_target_is_texture = false;
    }
    dev->target_size(g_target_w, g_target_h);
}

// Sets the device viewport from a rect in Unity's pixel coordinates (origin bottom-left).
void set_pixel_viewport(const Rect& r) {
    gfx::Device* dev = device();
    if (!dev) return;
    gfx::Viewport v;
    v.x = int(std::lround(r.x));
    v.width = int(std::lround(r.width));
    v.height = int(std::lround(r.height));
    int y = int(std::lround(r.y));
    v.y = g_target_is_texture ? y : g_target_h - y - v.height;
    dev->set_viewport(v);
}

// --- immediate geometry (GL and Blit) --------------------------------------------------------

struct ImmVertex {
    float pos[3];
    float uv[3];
    float color[4];
};
std::vector<ImmVertex> g_imm;
int g_imm_mode = -1;
ImmVertex g_imm_current = {{0, 0, 0}, {0, 0, 0}, {1, 1, 1, 1}};
std::unique_ptr<gfx::Buffer> g_imm_vb;

void draw_immediate(const std::vector<ImmVertex>& tris, gfx::Topology topo, const ShaderData& sd, int pass_index,
                    const Props& props, const std::vector<std::string>& keywords, const Matrix4& world) {
    gfx::Device* dev = device();
    if (!dev || tris.empty()) return;
    size_t bytes = tris.size() * sizeof(ImmVertex);
    if (!g_imm_vb || g_imm_vb->size < bytes) g_imm_vb = dev->create_buffer(gfx::BufferKind::Vertex, std::max<size_t>(bytes, 4096));
    if (!g_imm_vb) return;
    dev->update_buffer(g_imm_vb.get(), tris.data(), bytes);
    static const gfx::VertexAttrib attribs[3] = {
        {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0},
        {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 3, 0, 12},
        {gfx::Semantic::Color, 0, gfx::AttribFormat::Float32, 4, 0, 24},
    };
    gfx::DrawCall c;
    c.attribs = attribs;
    c.attrib_count = 3;
    c.streams[0] = {g_imm_vb.get(), uint32_t(sizeof(ImmVertex)), 0};
    c.stream_count = 1;
    c.topology = topo;
    c.index_count = uint32_t(tris.size());
    const SubShader* sub = sd.active();
    if (!sub) return;
    DrawEnv env = make_env(world);
    for (size_t i = 0; i < sub->passes.size(); i++) {
        if (pass_index >= 0 && int(i) != pass_index) continue;
        draw_pass(sd, sub->passes[i], props, keywords, env, c);
    }
}

Material* blit_material() {
    static Material* m = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        Shader* s = find_shader("Hidden/BlitCopy");
        if (!s) {
            RWARN("render", "Hidden/BlitCopy not found: Graphics.Blit without a material draws nothing");
            return nullptr;
        }
        m = new Material();
        m->name = "Hidden/BlitCopy";
        m->shader = s;
        m->hide_flags = 61;  // HideAndDontSave
        m->apply_shader_defaults();
    }
    return m;
}

}  // namespace

// --- device ----------------------------------------------------------------------------------

gfx::Device* device() {
    static bool sized = false;
    if (!sized) {
        sized = true;
        gfx::set_window_size(player::state.screen_width, player::state.screen_height);
        gfx::set_window_title("Radical");
    }
    return gfx::device();
}

Camera* current_camera() { return g_current; }
int frame_number() { return g_frame; }

RenderCounters& render_counters() {
    static RenderCounters c;
    return c;
}

// --- default textures ----------------------------------------------------------------------

gfx::Texture* default_texture(const std::string& name) {
    static std::unordered_map<std::string, std::unique_ptr<gfx::Texture>> cache;
    std::string key = name.empty() ? "gray" : name;
    auto it = cache.find(key);
    if (it != cache.end()) return it->second.get();
    uint8_t px[4] = {128, 128, 128, 128};
    if (key == "white") px[0] = px[1] = px[2] = px[3] = 255;
    else if (key == "black") px[0] = px[1] = px[2] = px[3] = 0;
    else if (key == "bump") { px[0] = 128; px[1] = 128; px[2] = 255; px[3] = 128; }
    else if (key == "red") { px[0] = 255; px[1] = px[2] = px[3] = 0; }
    gfx::Device* dev = device();
    std::unique_ptr<gfx::Texture> t;
    if (dev) {
        gfx::TextureDesc d;
        d.width = d.height = 1;
        t = dev->create_texture(d, px);
    }
    return cache.emplace(key, std::move(t)).first->second.get();
}

// --- cameras -------------------------------------------------------------------------------

void camera_target_size(const Camera* c, int& w, int& h) {
    if (auto* rt = dynamic_cast<RenderTexture*>(c ? c->target_texture : nullptr)) {
        w = rt->width;
        h = rt->height;
        return;
    }
    w = player::state.screen_width;
    h = player::state.screen_height;
    if (gfx::Device* dev = gfx::device()) dev->backbuffer_size(w, h);
}

Rect camera_pixel_rect(const Camera* c) {
    int w, h;
    camera_target_size(c, w, h);
    Rect r = c ? c->rect : Rect{0, 0, 1, 1};
    float x0 = std::clamp(r.x, 0.0f, 1.0f), y0 = std::clamp(r.y, 0.0f, 1.0f);
    float x1 = std::clamp(r.x + r.width, 0.0f, 1.0f), y1 = std::clamp(r.y + r.height, 0.0f, 1.0f);
    return {x0 * w, y0 * h, (x1 - x0) * w, (y1 - y0) * h};
}

Matrix4 camera_world_to_local_scaled(const Camera* c) {
    Transform* t = c && c->game_object ? c->game_object->transform() : nullptr;
    if (!t) return Matrix4::identity();
    Vector3 s = t->local_scale;
    for (Transform* p = t->parent; p; p = p->parent) s = {s.x * p->local_scale.x, s.y * p->local_scale.y, s.z * p->local_scale.z};
    return Matrix4::trs(t->position(), t->rotation(), s).inverse();
}

Matrix4 camera_world_to_camera(const Camera* c) { return Matrix4::scale(1, 1, -1) * camera_world_to_local_scaled(c); }

Matrix4 camera_projection(const Camera* c) {
    Rect pr = camera_pixel_rect(c);
    float aspect = pr.height > 0 ? pr.width / pr.height : 1;
    if (!c) return Matrix4::identity();
    if (c->orthographic) {
        float s = c->orthographic_size;
        return Matrix4::ortho(-s * aspect, s * aspect, -s, s, c->near_clip, c->far_clip);
    }
    return Matrix4::perspective(60.0f, aspect, c->near_clip, c->far_clip);
}

namespace {

void draw_queue_for(Camera* cam) {
    std::vector<Queued*> items;
    for (Queued& q : g_queue) {
        if (q.camera ? q.camera != cam : !((cam->culling_mask >> (q.layer & 31)) & 1u)) continue;
        if (!q.mesh || !q.material || !q.material->shader || !q.material->shader->data) continue;
        items.push_back(&q);
    }
    if (items.empty()) return;
    Vector3 cam_pos{0, 0, 0}, fwd{0, 0, 1};
    if (Transform* t = cam->game_object ? cam->game_object->transform() : nullptr) {
        cam_pos = t->position();
        fwd = rotate(t->rotation(), Vector3{0, 0, 1});
    }
    struct Key {
        Queued* q;
        int queue;
        float dist;
    };
    std::vector<Key> keys;
    for (Queued* q : items) {
        Vector3 c = q->matrix.point(q->mesh->center);
        Vector3 d{c.x - cam_pos.x, c.y - cam_pos.y, c.z - cam_pos.z};
        float dist = cam->orthographic ? d.x * fwd.x + d.y * fwd.y + d.z * fwd.z : std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
        keys.push_back({q, q->material->queue(), dist});
    }
    // Queue order; transparent (above 2500) back to front; ties keep call order.
    std::stable_sort(keys.begin(), keys.end(), [](const Key& a, const Key& b) {
        if (a.queue != b.queue) return a.queue < b.queue;
        if (a.queue > 2500 && a.dist != b.dist) return a.dist > b.dist;
        return false;
    });
    for (const Key& k : keys) {
        Queued& q = *k.q;
        const ShaderData& sd = *q.material->shader->data;
        const SubShader* sub = sd.active();
        if (!sub) continue;
        gfx::DrawCall c;
        if (!mesh_geometry(q.mesh, q.submesh, c)) continue;
        Props p{q.has_props ? &q.props : nullptr, &q.material->props, &sd};
        DrawEnv env = make_env(q.matrix);
        for (const ShaderPass& pass : sub->passes)
            if (pass_drawn_by_camera(pass)) draw_pass(sd, pass, p, q.material->keywords, env, c);
    }
}

void end_of_camera(Camera* cam) {
    // Items for this camera are drawn once.
    g_queue.erase(std::remove_if(g_queue.begin(), g_queue.end(), [&](const Queued& q) { return q.camera == cam; }),
                  g_queue.end());
}

}  // namespace

void render_camera_scene(Camera* cam) {
    gfx::Device* dev = device();
    if (!cam || !dev) return;
    RenderTexture* saved = g_active;
    Camera* saved_cam = g_current;
    g_current = cam;
    auto* target = dynamic_cast<RenderTexture*>(cam->target_texture);
    g_active = target;
    bind_device_target(target);
    set_pixel_viewport(camera_pixel_rect(cam));
    g_gl.view = camera_world_to_camera(cam);
    g_gl.proj = camera_projection(cam);
    g_gl.world = Matrix4::identity();
    const float bg[4] = {cam->background.r, cam->background.g, cam->background.b, cam->background.a};
    int cf = cam->clear_flags;
    if (cf == 1 || cf == 2) dev->clear(true, bg, true, 0.0f, true, 0);
    else if (cf == 3) dev->clear(false, bg, true, 0.0f, true, 0);
    draw_queue_for(cam);
    end_of_camera(cam);
    g_current = saved_cam;
    g_active = saved;
    bind_device_target(saved);
}

void render_frame(const std::vector<Camera*>& cameras, const CameraHooks& hooks, const std::string& where) {
    gfx::Device* dev = device();
    if (dev && !dev->pump_events()) player::state.quit_requested = true;
    std::vector<Camera*> cams = cameras;
    std::stable_sort(cams.begin(), cams.end(), [](Camera* a, Camera* b) {
        bool ta = a->target_texture != nullptr, tb = b->target_texture != nullptr;
        if (ta != tb) return ta;
        return a->depth < b->depth;
    });
    probe_before_cameras(cams);
    RenderTexture* saved_active = g_active;
    for (Camera* cam : cams) {
        g_current = cam;
        if (hooks.pre_render) hooks.pre_render(cam);
        int effects = hooks.image_effect_count ? hooks.image_effect_count(cam) : 0;
        auto* target = dynamic_cast<RenderTexture*>(cam->target_texture);
        RenderTexture* scene = target;
        RenderTexture* src = nullptr;
        if (effects > 0) {
            int w, h;
            camera_target_size(cam, w, h);
            src = get_temporary(w, h, fmt::R8G8B8A8_UNorm, fmt::D24_UNorm_S8_UInt, 1, 1, 0, 2, 1);
            scene = src;
        }
        g_active = scene;
        bind_device_target(scene);
        Rect pr = camera_pixel_rect(cam);
        if (src) pr = {0, 0, float(src->width), float(src->height)};
        set_pixel_viewport(pr);
        g_gl.view = camera_world_to_camera(cam);
        g_gl.proj = camera_projection(cam);
        g_gl.world = Matrix4::identity();
        if (dev) {
            const float bg[4] = {cam->background.r, cam->background.g, cam->background.b, cam->background.a};
            int cf = cam->clear_flags;
            if (cf == 1 || cf == 2) dev->clear(true, bg, true, 0.0f, true, 0);
            else if (cf == 3) dev->clear(false, bg, true, 0.0f, true, 0);
            draw_queue_for(cam);
        }
        end_of_camera(cam);
        if (hooks.render_object) hooks.render_object(cam);
        if (hooks.post_render) hooks.post_render(cam);
        if (effects > 0) {
            RenderTexture* in = src;
            for (int i = 0; i < effects; i++) {
                RenderTexture* out = i + 1 < effects ? get_temporary(in->width, in->height, in->color_format, fmt::None, 1, 1, 0, 2, 1)
                                                     : target;
                g_active = in;
                bind_device_target(in);
                if (hooks.image_effect) hooks.image_effect(cam, i, in, out);
                if (in != src) release_temporary(in);
                in = out;
            }
            release_temporary(src);
        }
        g_current = nullptr;
    }
    g_active = saved_active;
    bind_device_target(g_active);
    probe_after_cameras(cams, hooks);
    if (dev) dev->present(player::present_interval());
    // Items for no particular camera live for the frame.
    g_queue.erase(std::remove_if(g_queue.begin(), g_queue.end(), [](const Queued& q) { return q.camera == nullptr; }),
                  g_queue.end());
    // Temporaries unused for a while give back their memory.
    for (RenderTexture* rt : g_temporaries)
        if (!rt->temporary_in_use && g_frame - rt->temporary_last_used > 15 && rt->created()) rt->release();
    g_frame++;
    (void)where;
}

// --- immediate drawing -----------------------------------------------------------------------

RenderTexture* active_target() { return g_active; }

void set_active_target(RenderTexture* rt) {
    g_active = rt;
    bind_device_target(rt);
    set_pixel_viewport({0, 0, float(g_target_w), float(g_target_h)});
}

bool set_pass(Material* m, int pass) {
    g_pass = PassSnapshot();
    if (!m || !m->shader || !m->shader->data) return false;
    const SubShader* sub = m->shader->data->active();
    if (!sub || pass < 0 || size_t(pass) >= sub->passes.size()) return false;
    g_pass.valid = true;
    g_pass.shader = m->shader->data;
    g_pass.pass = pass;
    g_pass.props = m->props;
    g_pass.keywords = m->keywords;
    return true;
}

void draw_mesh_now(Mesh* mesh, int submesh, const Matrix4& model) {
    render_counters().draw_mesh_now++;
    if (!g_pass.valid || !mesh || !device()) return;
    const SubShader* sub = g_pass.shader->active();
    if (!sub) return;
    Props p{nullptr, &g_pass.props, g_pass.shader.get()};
    DrawEnv env = make_env(model);
    int first = submesh < 0 ? 0 : submesh, last = submesh < 0 ? int(mesh->submeshes.size()) - 1 : submesh;
    for (int s = first; s <= last; s++) {
        gfx::DrawCall c;
        if (!mesh_geometry(mesh, s, c)) continue;
        draw_pass(*g_pass.shader, sub->passes[size_t(g_pass.pass)], p, g_pass.keywords, env, c);
    }
}

void blit(Texture* src, RenderTexture* dst, Material* mat, int pass) {
    if (!mat) mat = blit_material();
    if (!mat || !mat->shader || !mat->shader->data || !device()) return;
    // Graphics.Blit sets the material's main texture to the source.
    mat->props.set_texture(builtins().main_tex, src);
    MatrixState saved = g_gl;
    set_active_target(dst);
    if (!dst && g_current) set_pixel_viewport(camera_pixel_rect(g_current));
    g_gl.view = Matrix4::identity();
    g_gl.world = Matrix4::identity();
    g_gl.proj = Matrix4::ortho(0, 1, 0, 1, -1, 100);
    std::vector<ImmVertex> v = {
        {{0, 0, 0.1f}, {0, 0, 0}, {1, 1, 1, 1}}, {{0, 1, 0.1f}, {0, 1, 0}, {1, 1, 1, 1}}, {{1, 1, 0.1f}, {1, 1, 0}, {1, 1, 1, 1}},
        {{0, 0, 0.1f}, {0, 0, 0}, {1, 1, 1, 1}}, {{1, 1, 0.1f}, {1, 1, 0}, {1, 1, 1, 1}}, {{1, 0, 0.1f}, {1, 0, 0}, {1, 1, 1, 1}},
    };
    Props p{nullptr, &mat->props, mat->shader->data.get()};
    draw_immediate(v, gfx::Topology::Triangles, *mat->shader->data, pass, p, mat->keywords, Matrix4::identity());
    g_gl = saved;
}

void queue_mesh(Mesh* mesh, int submesh, const Matrix4& matrix, Material* mat, int layer, Camera* cam,
                const MaterialPropertyBlock* props) {
    render_counters().draw_mesh++;
    if (!mesh || !mat) return;
    Queued q{mesh, submesh, matrix, mat, layer, cam, PropertySheet(), props != nullptr, g_queue_order++};
    if (props) q.props = props->props;
    g_queue.push_back(std::move(q));
}

// --- GL --------------------------------------------------------------------------------------

void gl_push_matrix() { g_gl_stack.push_back(g_gl); }

void gl_pop_matrix() {
    if (g_gl_stack.empty()) return;
    g_gl = g_gl_stack.back();
    g_gl_stack.pop_back();
}

void gl_load_pixel_matrix(float left, float right, float bottom, float top) {
    g_gl.proj = Matrix4::ortho(left, right, bottom, top, -1, 100);
    g_gl.view = Matrix4::identity();
    g_gl.world = Matrix4::identity();
}

void gl_load_ortho() {
    g_gl.proj = Matrix4::ortho(0, 1, 0, 1, -1, 100);
    g_gl.view = Matrix4::identity();
    g_gl.world = Matrix4::identity();
}

void gl_load_identity() {
    g_gl.view = Matrix4::identity();
    g_gl.world = Matrix4::identity();
}

void gl_clear(bool depth, bool color, const Color& c, float z) {
    gfx::Device* dev = device();
    if (!dev) return;
    bind_device_target(g_active);
    const float rgba[4] = {c.r, c.g, c.b, c.a};
    dev->clear(color, rgba, depth, 1.0f - z, depth, 0);
}

void gl_begin(int mode) {
    g_imm.clear();
    g_imm_mode = mode;
}

void gl_vertex(float x, float y, float z) {
    ImmVertex v = g_imm_current;
    v.pos[0] = x;
    v.pos[1] = y;
    v.pos[2] = z;
    g_imm.push_back(v);
}

void gl_texcoord(float x, float y, float z) {
    g_imm_current.uv[0] = x;
    g_imm_current.uv[1] = y;
    g_imm_current.uv[2] = z;
}

void gl_color(const Color& c) {
    g_imm_current.color[0] = c.r;
    g_imm_current.color[1] = c.g;
    g_imm_current.color[2] = c.b;
    g_imm_current.color[3] = c.a;
}

void gl_end() {
    if (g_imm_mode < 0 || !g_pass.valid) {
        g_imm.clear();
        g_imm_mode = -1;
        return;
    }
    // Lists draw straight from g_imm; quads and strips are expanded into `out` first.
    std::vector<ImmVertex> out;
    const std::vector<ImmVertex>* tris = &g_imm;
    gfx::Topology topo = gfx::Topology::Triangles;
    switch (g_imm_mode) {
        case 7:  // QUADS
            for (size_t i = 0; i + 3 < g_imm.size(); i += 4)
                for (size_t k : {0, 1, 2, 0, 2, 3}) out.push_back(g_imm[i + k]);
            tris = &out;
            break;
        case 5:  // TRIANGLE_STRIP
            for (size_t i = 0; i + 2 < g_imm.size(); i++) {
                if (i & 1) {
                    out.push_back(g_imm[i + 1]);
                    out.push_back(g_imm[i]);
                } else {
                    out.push_back(g_imm[i]);
                    out.push_back(g_imm[i + 1]);
                }
                out.push_back(g_imm[i + 2]);
            }
            tris = &out;
            break;
        case 1: topo = gfx::Topology::Lines; break;
        case 2: topo = gfx::Topology::LineStrip; break;
        default: break;  // TRIANGLES
    }
    bind_device_target(g_active);
    Props p{nullptr, &g_pass.props, g_pass.shader.get()};
    draw_immediate(*tris, topo, *g_pass.shader, g_pass.pass, p, g_pass.keywords, g_gl.world);
    g_imm.clear();
    g_imm_mode = -1;
}

// --- read-back and temporaries -----------------------------------------------------------------

bool read_back(RenderTexture* rt, int x, int y, int w, int h, std::vector<uint8_t>& rgba) {
    gfx::Device* dev = device();
    if (!dev) return false;
    if (rt) {
        if (!rt->gpu()) return false;
        return dev->read_pixels(rt->color.get(), x, y, w, h, rgba);
    }
    int bw, bh;
    dev->backbuffer_size(bw, bh);
    std::vector<uint8_t> top_first;
    if (!dev->read_pixels(nullptr, x, bh - y - h, w, h, top_first)) return false;
    rgba.resize(top_first.size());
    size_t row = size_t(w) * 4;
    for (int r = 0; r < h; r++) std::memcpy(&rgba[size_t(r) * row], &top_first[size_t(h - 1 - r) * row], row);
    return true;
}

RenderTexture* get_temporary(int w, int h, int32_t color_format, int32_t depth_format, int msaa, int mips, uint32_t flags,
                             int dimension, int volume_depth) {
    for (RenderTexture* rt : g_temporaries) {
        if (rt->temporary_in_use || rt->width != w || rt->height != h || rt->color_format != color_format ||
            rt->depth_format != depth_format || rt->msaa != msaa || rt->dimension != dimension ||
            rt->volume_depth != volume_depth || rt->creation_flags != flags)
            continue;
        rt->temporary_in_use = true;
        rt->temporary_last_used = g_frame;
        return rt;
    }
    auto* rt = new RenderTexture();
    rt->name = "TempBuffer " + std::to_string(g_temporaries.size() + 1) + " " + std::to_string(w) + "x" + std::to_string(h);
    rt->width = w;
    rt->height = h;
    rt->color_format = color_format;
    rt->depth_format = depth_format;
    rt->msaa = msaa;
    rt->mip_count = mips;
    rt->use_mipmap = (flags & 1u) != 0;
    rt->creation_flags = flags;
    rt->dimension = dimension;
    rt->volume_depth = volume_depth;
    rt->srgb = fmt::is_srgb(color_format);
    rt->temporary = true;
    rt->temporary_in_use = true;
    rt->temporary_last_used = g_frame;
    rt->managed_class = render_classes().render_texture;
    g_temporaries.push_back(rt);
    return rt;
}

void release_temporary(RenderTexture* rt) {
    if (!rt || !rt->temporary) return;
    rt->temporary_in_use = false;
    rt->temporary_last_used = g_frame;
}

}  // namespace radical::render
