// uGUI native objects, serialized loaders, canvas lifecycle, and CanvasRenderer drawing.
#include "render/ui.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <unordered_map>

#include "assets/assets.h"
#include "assets/settings.h"
#include "core/log.h"
#include "player/player.h"
#include "render/formats.h"
#include "render/material.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "serialize/classes.h"

namespace radical::render {

namespace {

namespace ser = serialize;
namespace u = serialize::unity;

float compute_inherited_alpha(const GameObject* go) {
    float a = 1.0f;
    for (const GameObject* cur = go; cur && !cur->is_destroyed();) {
        bool ignore_parents = false;
        for (Component* c : cur->components) {
            if (c && !c->is_destroyed() && c->class_id == ClassID::CanvasGroup) {
                auto* cg = static_cast<CanvasGroup*>(c);
                if (cg->enabled) {
                    a *= std::clamp(cg->alpha, 0.0f, 1.0f);
                    if (cg->ignore_parent_groups) ignore_parents = true;
                }
            }
        }
        if (ignore_parents) break;
        Transform* t = cur->transform();
        cur = (t && t->parent && !t->parent->is_destroyed()) ? t->parent->game_object : nullptr;
    }
    return a;
}

// Walks ancestors looking for the MethodInfo of OnRectTransformDimensionsChange (cached per class).
const MethodInfo* dimensions_change_method(Il2CppClass* klass) {
    static std::unordered_map<Il2CppClass*, const MethodInfo*> cache;
    auto it = cache.find(klass);
    if (it != cache.end()) return it->second;
    const MethodInfo* found = nullptr;
    for (Il2CppClass* k = klass; k && k != managed::classes.mono_behaviour; k = il2cpp::il2cpp_class_get_parent(k)) {
        void* iter = nullptr;
        while (const MethodInfo* m = il2cpp::il2cpp_class_get_methods(k, &iter)) {
            if (il2cpp::il2cpp_method_get_param_count(m) == 0 && il2cpp::il2cpp_method_is_instance(m) &&
                std::strcmp(il2cpp::il2cpp_method_get_name(m), "OnRectTransformDimensionsChange") == 0) {
                found = m;
                break;
            }
        }
        if (found) break;
    }
    cache.emplace(klass, found);
    return found;
}

void collect_subtree_mb_ids(GameObject* go, std::vector<int32_t>& out) {
    if (!go || go->is_destroyed() || !go->active_self()) return;
    for (Component* c : go->components) {
        if (c && !c->is_destroyed() && c->class_id == ClassID::MonoBehaviour) {
            auto* mb = static_cast<MonoBehaviour*>(c);
            if (mb->enabled) out.push_back(mb->instance_id);  // also before Awake, as Unity sends it
        }
    }
    Transform* t = go->transform();
    if (!t) return;
    for (Transform* ch : t->children) {
        if (ch && !ch->is_destroyed() && ch->game_object) collect_subtree_mb_ids(ch->game_object, out);
    }
}

// The behaviours of a RectTransform whose size changed by (dw, dh), then of its child RectTransforms (each of them,
// as Unity does, even one whose own size stays), and on down through each child whose size changed too: a child's
// rect is (anchorMax - anchorMin) * the parent's rect + sizeDelta, so it changes by the anchors' span times the
// parent's change. `parent_resized`: sent because the parent's size changed, whatever this one's did.
void collect_resized_mb_ids(RectTransform* rt, float dw, float dh, bool parent_resized, std::vector<int32_t>& out) {
    constexpr float eps = 1e-4f;
    const bool resized = std::fabs(dw) > eps || std::fabs(dh) > eps;
    if (!rt || rt->is_destroyed() || (!resized && !parent_resized)) return;
    GameObject* go = rt->game_object;
    if (!go || go->is_destroyed() || !go->active_self()) return;
    for (Component* c : go->components) {
        if (c && !c->is_destroyed() && c->class_id == ClassID::MonoBehaviour) {
            auto* mb = static_cast<MonoBehaviour*>(c);
            if (mb->enabled) out.push_back(mb->instance_id);  // also before Awake, as Unity sends it
        }
    }
    if (!resized) return;
    for (Transform* ch : rt->children) {
        if (!ch || ch->class_id != ClassID::RectTransform) continue;
        auto* crt = static_cast<RectTransform*>(ch);
        collect_resized_mb_ids(crt, (crt->anchor_max.x - crt->anchor_min.x) * dw,
                               (crt->anchor_max.y - crt->anchor_min.y) * dh, true, out);
    }
}

// RectTransforms an Animator resized this pass, with their rects from before its first write (rect_transform_animated).
std::vector<std::pair<int32_t, Rect>> g_animated_rects;

DimensionsChangeObserver g_dimensions_observer = nullptr;

void send_dimensions_change(const std::vector<int32_t>& ids) {
    if (ids.empty()) return;
    std::string prev_phase = icalls::current_phase();
    for (int32_t id : ids) {
        Object* o = find_object(id);
        if (!o || o->is_destroyed() || o->class_id != ClassID::MonoBehaviour) continue;
        auto* mb = static_cast<MonoBehaviour*>(o);
        if (!mb->enabled || !mb->game_object || !player::active_in_hierarchy(mb->game_object)) continue;
        if (g_dimensions_observer) g_dimensions_observer(id);
        Il2CppClass* k = mb->managed_class.load(std::memory_order_acquire);
        if (!k) continue;
        const MethodInfo* m = dimensions_change_method(k);
        if (!m) continue;
        Il2CppObject* wrapper = managed::wrapper_of(mb);
        if (!wrapper) continue;
        std::string what = managed::class_full_name(k) + ".OnRectTransformDimensionsChange";
        icalls::set_phase(what);
        managed::invoke(m, wrapper, nullptr, what.c_str());
    }
    icalls::set_phase(prev_phase);
}

void notify_subtree_dimensions_change(GameObject* root) {
    if (!root || root->is_destroyed() || !player::active_in_hierarchy(root)) return;
    std::vector<int32_t> ids;
    collect_subtree_mb_ids(root, ids);
    send_dimensions_change(ids);
}

// dn2cpp multicast delegate invocation for zero-argument Canvas.WillRenderCanvases.
void invoke_dn2cpp_void_delegate(Il2CppObject* del) {
    if (!del) return;
    managed::DispatchScope dispatch;
    size_t hdr = managed::object_header_size();
    auto* base = reinterpret_cast<uint8_t*>(del);
    void* target = *reinterpret_cast<void**>(base + hdr);
    void* method = *reinterpret_cast<void**>(base + hdr + sizeof(void*));
    auto* prev = *reinterpret_cast<Il2CppObject**>(base + hdr + 2 * sizeof(void*));
    if (prev) invoke_dn2cpp_void_delegate(prev);
    if (!method) return;
    if (target) reinterpret_cast<void (*)(void*)>(method)(target);
    else reinterpret_cast<void (*)()>(method)();
}

void invoke_canvas_static_event(const char* method_name, const char* field_name) {
    Il2CppClass* cls = render_classes().canvas;
    if (!cls) return;
    std::string prev_phase = icalls::current_phase();
    std::string what = std::string("Canvas.") + method_name;
    icalls::set_phase(what);
    if (const MethodInfo* m = il2cpp::il2cpp_class_get_method_from_name(cls, method_name, 0)) {
        managed::invoke(m, nullptr, nullptr, what.c_str());
        icalls::set_phase(prev_phase);
        return;
    }
    if (il2cpp::il2cpp_array_data_ptr != nullptr) {
        if (FieldInfo* f = il2cpp::il2cpp_class_get_field_from_name(cls, field_name)) {
            Il2CppObject* del = nullptr;
            il2cpp::il2cpp_field_static_get_value(f, &del);
            if (del) {
                try {
                    invoke_dn2cpp_void_delegate(del);
                } catch (...) {
                    RERROR("ui", "exception while invoking Canvas.%s", field_name);
                }
            }
        }
    }
    icalls::set_phase(prev_phase);
}

bool live_active_canvas(Canvas* c) {
    return c && !c->is_destroyed() && !c->persistent_asset && c->enabled && c->game_object &&
           !c->game_object->is_destroyed() && !c->game_object->persistent_asset &&
           player::active_in_hierarchy(c->game_object);
}

// True when a Canvas acts as an Overlay canvas (renderMode == Overlay, or Camera mode with null camera).
bool canvas_is_overlay(const Canvas* c) {
    const Canvas* root = c ? c->root_canvas() : nullptr;
    if (!root) return false;
    if (root->render_mode == 0) return true;
    if (root->render_mode == 1 && !root->live_world_camera()) return true;
    return false;
}

Material* make_builtin_material(const char* shader_name, const char* fallback_shader, const char* mat_name) {
    Shader* s = find_shader(shader_name);
    if (!s && fallback_shader) s = find_shader(fallback_shader);
    if (!s) {
        RWARN("ui", "default UI shader '%s' not found", shader_name);
        return nullptr;
    }
    auto* m = new Material();
    m->name = mat_name;
    m->shader = s;
    m->hide_flags = 61;  // HideAndDontSave
    m->managed_class = render_classes().material;
    m->apply_shader_defaults();
    return m;
}

// Read float4 vertex color from a CanvasMesh color channel (UNorm8 or Float32).
void read_color(const CanvasMesh::Channel* ch, int32_t i, float out[4]) {
    if (!ch || ch->dim < 3 || ch->data.empty()) {
        out[0] = out[1] = out[2] = out[3] = 1.0f;
        return;
    }
    size_t elem = gfx::attrib_format_bytes(ch->format) * size_t(ch->dim);
    if (size_t(i + 1) * elem > ch->data.size()) {
        out[0] = out[1] = out[2] = out[3] = 1.0f;
        return;
    }
    const uint8_t* p = ch->data.data() + size_t(i) * elem;
    if (ch->format == gfx::AttribFormat::UNorm8) {
        out[0] = float(p[0]) / 255.0f;
        out[1] = float(p[1]) / 255.0f;
        out[2] = float(p[2]) / 255.0f;
        out[3] = ch->dim >= 4 ? float(p[3]) / 255.0f : 1.0f;
    } else if (ch->format == gfx::AttribFormat::Float32) {
        std::memcpy(out, p, size_t(std::min<uint8_t>(ch->dim, 4)) * 4);
        if (ch->dim < 4) out[3] = 1.0f;
    } else {
        out[0] = out[1] = out[2] = out[3] = 1.0f;
    }
}

struct UIPropIds {
    int32_t main_tex, alpha_tex, tex_sample_add, clip_rect, ui_soft_x, ui_soft_y, gui_ztest;
    UIPropIds() {
        main_tex = property_id("_MainTex");
        alpha_tex = property_id("_AlphaTex");
        tex_sample_add = property_id("_TextureSampleAdd");
        clip_rect = property_id("_ClipRect");
        ui_soft_x = property_id("_UIMaskSoftnessX");
        ui_soft_y = property_id("_UIMaskSoftnessY");
        gui_ztest = property_id("unity_GUIZTestMode");
    }
};
const UIPropIds& ui_props() {
    static UIPropIds p;
    return p;
}

inline Matrix4 mul_affine_ui(const Matrix4& a, const Matrix4& b) {
    Matrix4 o;
    const float* am = a.m;
    const float* bm = b.m;
    for (int col = 0; col < 3; col++) {
        const float b0 = bm[col * 4 + 0], b1 = bm[col * 4 + 1], b2 = bm[col * 4 + 2];
        o.m[col * 4 + 0] = am[0] * b0 + am[4] * b1 + am[8] * b2;
        o.m[col * 4 + 1] = am[1] * b0 + am[5] * b1 + am[9] * b2;
        o.m[col * 4 + 2] = am[2] * b0 + am[6] * b1 + am[10] * b2;
        o.m[col * 4 + 3] = 0.0f;
    }
    const float t0 = bm[12], t1 = bm[13], t2 = bm[14];
    o.m[12] = am[0] * t0 + am[4] * t1 + am[8] * t2 + am[12];
    o.m[13] = am[1] * t0 + am[5] * t1 + am[9] * t2 + am[13];
    o.m[14] = am[2] * t0 + am[6] * t1 + am[10] * t2 + am[14];
    o.m[15] = 1.0f;
    return o;
}

inline Matrix4 compose_local_affine(const Matrix4& m, const Transform* c) {
    const Vector3 p = c->class_id == ClassID::Transform ? c->local_position : c->effective_local_position();
    const Quaternion& q = c->local_rotation;
    const Vector3& s = c->local_scale;
    if (q.x == 0.0f && q.y == 0.0f && q.z == 0.0f && s.x == 1.0f && s.y == 1.0f && s.z == 1.0f) {
        if (p.x == 0.0f && p.y == 0.0f && p.z == 0.0f) return m;
        Matrix4 o = m;
        o.m[12] += m.m[0] * p.x + m.m[4] * p.y + m.m[8] * p.z;
        o.m[13] += m.m[1] * p.x + m.m[5] * p.y + m.m[9] * p.z;
        o.m[14] += m.m[2] * p.x + m.m[6] * p.y + m.m[10] * p.z;
        return o;
    }
    return mul_affine_ui(m, Matrix4::trs(p, q, s));
}

void write_multiplied_colors(const CanvasMesh::Channel* col_ch, int32_t vc, const Color& tint, float eff_a,
                             float* out) {
    if (!col_ch || col_ch->dim < 3 || col_ch->data.empty()) {
        for (int32_t i = 0; i < vc; i++) {
            out[0] = tint.r;
            out[1] = tint.g;
            out[2] = tint.b;
            out[3] = eff_a;
            out += 4;
        }
        return;
    }
    if (col_ch->format == gfx::AttribFormat::UNorm8 && col_ch->dim == 4 && size_t(vc) * 4 <= col_ch->data.size()) {
        const float sr = tint.r * (1.0f / 255.0f);
        const float sg = tint.g * (1.0f / 255.0f);
        const float sb = tint.b * (1.0f / 255.0f);
        const float sa = eff_a * (1.0f / 255.0f);
        const uint8_t* p = col_ch->data.data();
        for (int32_t i = 0; i < vc; i++, p += 4, out += 4) {
            out[0] = float(p[0]) * sr;
            out[1] = float(p[1]) * sg;
            out[2] = float(p[2]) * sb;
            out[3] = float(p[3]) * sa;
        }
        return;
    }
    if (col_ch->format == gfx::AttribFormat::Float32 && col_ch->dim == 4 && size_t(vc) * 16 <= col_ch->data.size()) {
        const auto* p = reinterpret_cast<const float*>(col_ch->data.data());
        for (int32_t i = 0; i < vc; i++, p += 4, out += 4) {
            out[0] = p[0] * tint.r;
            out[1] = p[1] * tint.g;
            out[2] = p[2] * tint.b;
            out[3] = p[3] * eff_a;
        }
        return;
    }
    for (int32_t i = 0; i < vc; i++, out += 4) {
        float c[4];
        read_color(col_ch, i, c);
        out[0] = c[0] * tint.r;
        out[1] = c[1] * tint.g;
        out[2] = c[2] * tint.b;
        out[3] = c[3] * eff_a;
    }
}

struct CanvasBatchExtra {
    uint8_t ch = 0;
    gfx::AttribFormat format = gfx::AttribFormat::Float32;
    uint8_t dim = 0;
    uint32_t stride = 0;
    std::vector<uint8_t> bytes;
};

struct CanvasBatch {
    Material* mat = nullptr;
    Texture* main_tex = nullptr;
    Texture* alpha_tex = nullptr;
    bool has_rect_clipping = false;
    Rect clip_rect{};
    Vector2 clip_softness{};
    bool is_alpha8 = false;
    std::vector<float> pos;
    std::vector<float> col;
    std::vector<CanvasBatchExtra> extras;
    size_t extra_count = 0;
    std::vector<uint16_t> indices;
    uint32_t vertex_count = 0;
    uint32_t item_count = 0;

    void clear_data() {
        mat = nullptr;
        main_tex = nullptr;
        alpha_tex = nullptr;
        pos.clear();
        col.clear();
        for (size_t i = 0; i < extra_count; i++) extras[i].bytes.clear();
        extra_count = 0;
        indices.clear();
        vertex_count = 0;
        item_count = 0;
    }
};

void flush_canvas_batch(CanvasBatch& batch, const Matrix4& canvas_to_world) {
    if (batch.vertex_count == 0 || batch.indices.empty() || !batch.mat || batch.mat->is_destroyed()) {
        batch.clear_data();
        return;
    }
    const UIPropIds& up = ui_props();
    static PropertySheet overrides;
    overrides.clear();
    if (batch.main_tex && !batch.main_tex->is_destroyed()) overrides.set_texture(up.main_tex, batch.main_tex);
    if (batch.alpha_tex && !batch.alpha_tex->is_destroyed()) overrides.set_texture(up.alpha_tex, batch.alpha_tex);

    static const std::vector<std::string> kClipRectKeyword = {"UNITY_UI_CLIP_RECT"};
    const std::vector<std::string>* extra_kw = nullptr;
    if (batch.has_rect_clipping) {
        const float rect4[4] = {batch.clip_rect.x, batch.clip_rect.y, batch.clip_rect.x + batch.clip_rect.width,
                                batch.clip_rect.y + batch.clip_rect.height};
        overrides.set_vector(up.clip_rect, rect4);
        overrides.set_float(up.ui_soft_x, batch.clip_softness.x);
        overrides.set_float(up.ui_soft_y, batch.clip_softness.y);
        extra_kw = &kClipRectKeyword;
    } else {
        const float huge[4] = {-32767.0f, -32767.0f, 32767.0f, 32767.0f};
        overrides.set_vector(up.clip_rect, huge);
        overrides.set_float(up.ui_soft_x, 0.0f);
        overrides.set_float(up.ui_soft_y, 0.0f);
    }
    const float add[4] = {batch.is_alpha8 ? 1.0f : 0.0f, batch.is_alpha8 ? 1.0f : 0.0f,
                          batch.is_alpha8 ? 1.0f : 0.0f, 0.0f};
    overrides.set_vector(up.tex_sample_add, add);

    TransientStream streams[Mesh::kChannels];
    int sc = 0;
    streams[sc++] = {{gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0}, batch.pos.data(), 12,
                     batch.vertex_count};
    streams[sc++] = {{gfx::Semantic::Color, 0, gfx::AttribFormat::Float32, 4, 0, 0}, batch.col.data(), 16,
                     batch.vertex_count};
    for (size_t i = 0; i < batch.extra_count && sc < Mesh::kChannels; i++) {
        const CanvasBatchExtra& ex = batch.extras[i];
        uint8_t idx = 0;
        gfx::Semantic sem = mesh_channel_semantic(ex.ch, idx);
        streams[sc++] = {{sem, idx, ex.format, ex.dim, 0, 0}, ex.bytes.data(), ex.stride, batch.vertex_count};
    }

    TransientDraw td;
    td.material = batch.mat;
    td.override_props = &overrides;
    td.extra_keywords = extra_kw;
    td.world = canvas_to_world;
    td.streams = streams;
    td.stream_count = sc;
    td.indices = batch.indices.data();
    td.index_count = uint32_t(batch.indices.size());
    td.index32 = false;
    td.topology = gfx::Topology::Triangles;
    td.camera_pass_only = false;
    submit_transient_draw(td);
    if (batch.item_count > 1) {
        render_counters().batches++;
        render_counters().batched_draws += batch.item_count;
    }
    batch.clear_data();
}

// Returns true if at least one submesh reached the device. A UI.Mask's pop pass (stencil decrement) must run only
// when its push pass drew, or the stencil reference of every later masked draw is off by one.
bool draw_canvas_renderer(CanvasRenderer* cr, const Matrix4& to_canvas, const Matrix4& canvas_to_world,
                          float inherited_alpha, bool pop_pass, CanvasBatch* batch) {
    if (!cr || cr->is_destroyed() || cr->cull) return false;
    const CanvasRenderer::Data* d = cr->data();
    if (!d || d->mesh_data.empty()) return false;
    const auto& mats = pop_pass ? d->pop_materials : d->materials;
    if (mats.empty()) return false;

    const float eff_a = cr->color.a * inherited_alpha;
    if (!pop_pass && cr->cull_transparent_mesh && eff_a <= 0.0f) return false;

    const CanvasMesh::Channel* pos_ch = d->mesh_data.find_channel(0);
    if (!pos_ch || pos_ch->format != gfx::AttribFormat::Float32 || pos_ch->dim < 2) return false;
    const int32_t vc = d->mesh_data.vertex_count;
    const size_t pos_elem = size_t(pos_ch->dim) * 4;
    if (vc <= 0 || size_t(vc) * pos_elem > pos_ch->data.size()) return false;

    const UIPropIds& up = ui_props();
    static const std::vector<std::string> kClipRectKeyword = {"UNITY_UI_CLIP_RECT"};
    const std::vector<std::string>* extra_kw = cr->has_rect_clipping ? &kClipRectKeyword : nullptr;
    Texture* bound_main = (d->texture && !d->texture->is_destroyed()) ? d->texture : nullptr;
    Texture* bound_alpha = (d->alpha_texture && !d->alpha_texture->is_destroyed()) ? d->alpha_texture : nullptr;

    // Fast path: merge consecutive single-submesh triangle CanvasRenderers that share material/textures/clip/layout.
    if (batch && !pop_pass && !cr->has_pop_instruction && d->secondary_textures.empty() &&
        d->mesh_data.submeshes.size() == 1) {
        const CanvasMesh::SubMesh& sm = d->mesh_data.submeshes[0];
        Material* mat = mats[0];
        if (sm.index_count > 0 && !sm.index32 && sm.topology == 0 && sm.data.size() >= size_t(sm.index_count) * 2 &&
            vc <= 65535 && mat && !mat->is_destroyed() &&
            ((batch->vertex_count > 0 && batch->mat == mat && batch->has_rect_clipping == cr->has_rect_clipping) ||
             material_allows_geometry_batching(mat, extra_kw, false))) {
            Texture* eff_tex = bound_main;
            if (!eff_tex) {
                if (const PropValue* pv = mat->props.find(up.main_tex))
                    if (Texture* t = pv->texture(); t && !t->is_destroyed()) eff_tex = t;
            }
            bool is_alpha8 = false;
            if (eff_tex && eff_tex->class_id == ClassID::Texture2D)
                is_alpha8 = (static_cast<Texture2D*>(eff_tex)->texture_format == fmt::tex::Alpha8);

            // Gather valid extra channels (excluding 0=pos, 3=color).
            const CanvasMesh::Channel* ex_chs[Mesh::kChannels];
            uint32_t ex_strides[Mesh::kChannels];
            int ex_n = 0;
            for (const CanvasMesh::Channel& c : d->mesh_data.channels) {
                if (c.ch == 0 || c.ch == 3 || c.data.empty() || ex_n + 2 >= Mesh::kChannels) continue;
                uint32_t stride = uint32_t(gfx::attrib_format_bytes(c.format) * size_t(c.dim));
                if (size_t(vc) * stride > c.data.size()) continue;
                ex_chs[ex_n] = &c;
                ex_strides[ex_n] = stride;
                ex_n++;
            }

            bool same = batch->vertex_count > 0 && batch->vertex_count + uint32_t(vc) <= 65535 &&
                        batch->mat == mat && batch->main_tex == bound_main && batch->alpha_tex == bound_alpha &&
                        batch->has_rect_clipping == cr->has_rect_clipping && batch->is_alpha8 == is_alpha8 &&
                        int(batch->extra_count) == ex_n;
            if (same && cr->has_rect_clipping) {
                same = std::memcmp(&batch->clip_rect, &d->clip_rect, sizeof(Rect)) == 0 &&
                       std::memcmp(&batch->clip_softness, &d->clipping_softness, sizeof(Vector2)) == 0;
            }
            if (same) {
                for (int i = 0; i < ex_n; i++) {
                    if (batch->extras[size_t(i)].ch != ex_chs[i]->ch ||
                        batch->extras[size_t(i)].format != ex_chs[i]->format ||
                        batch->extras[size_t(i)].dim != ex_chs[i]->dim) {
                        same = false;
                        break;
                    }
                }
            }
            if (!same) {
                if (batch->vertex_count > 0) flush_canvas_batch(*batch, canvas_to_world);
                batch->mat = mat;
                batch->main_tex = bound_main;
                batch->alpha_tex = bound_alpha;
                batch->has_rect_clipping = cr->has_rect_clipping;
                batch->clip_rect = d->clip_rect;
                batch->clip_softness = d->clipping_softness;
                batch->is_alpha8 = is_alpha8;
                if (batch->extras.size() < size_t(ex_n)) batch->extras.resize(size_t(ex_n));
                batch->extra_count = size_t(ex_n);
                for (int i = 0; i < ex_n; i++) {
                    batch->extras[size_t(i)].ch = ex_chs[i]->ch;
                    batch->extras[size_t(i)].format = ex_chs[i]->format;
                    batch->extras[size_t(i)].dim = ex_chs[i]->dim;
                    batch->extras[size_t(i)].stride = ex_strides[i];
                    batch->extras[size_t(i)].bytes.clear();
                }
            }

            const uint32_t base_v = batch->vertex_count;
            const size_t pos_off = batch->pos.size();
            batch->pos.resize(pos_off + size_t(vc) * 3);
            float* pout = batch->pos.data() + pos_off;
            const uint8_t* psrc = pos_ch->data.data();
            const bool has_z = pos_ch->dim >= 3;
            for (int32_t i = 0; i < vc; i++, psrc += pos_elem, pout += 3) {
                const auto* fp = reinterpret_cast<const float*>(psrc);
                const Vector3 cp = to_canvas.point(Vector3{fp[0], fp[1], has_z ? fp[2] : 0.0f});
                pout[0] = cp.x;
                pout[1] = cp.y;
                pout[2] = cp.z;
            }

            const size_t col_off = batch->col.size();
            batch->col.resize(col_off + size_t(vc) * 4);
            write_multiplied_colors(d->mesh_data.find_channel(3), vc, cr->color, eff_a, batch->col.data() + col_off);

            for (int i = 0; i < ex_n; i++) {
                auto& dst = batch->extras[size_t(i)].bytes;
                const size_t nbytes = size_t(vc) * ex_strides[i];
                const size_t off = dst.size();
                dst.resize(off + nbytes);
                std::memcpy(dst.data() + off, ex_chs[i]->data.data(), nbytes);
            }

            const size_t idx_off = batch->indices.size();
            const size_t ic = sm.index_count;
            batch->indices.resize(idx_off + ic);
            const auto* isrc = reinterpret_cast<const uint16_t*>(sm.data.data());
            uint16_t* idst = batch->indices.data() + idx_off;
            if (base_v == 0) {
                std::memcpy(idst, isrc, ic * 2);
            } else {
                const uint16_t bv = uint16_t(base_v);
                for (size_t i = 0; i < ic; i++) idst[i] = uint16_t(isrc[i] + bv);
            }
            batch->vertex_count += uint32_t(vc);
            batch->item_count++;
            return true;
        }
    }

    if (batch && batch->vertex_count > 0) flush_canvas_batch(*batch, canvas_to_world);

    // Transform positions into root Canvas local space so _ClipRect and TMP scale match Unity.
    static std::vector<float> xform_pos;
    static std::vector<float> mul_col;
    xform_pos.resize(size_t(vc) * 3);
    mul_col.resize(size_t(vc) * 4);

    const uint8_t* psrc = pos_ch->data.data();
    const bool has_z = pos_ch->dim >= 3;
    for (int32_t i = 0; i < vc; i++, psrc += pos_elem) {
        const auto* src = reinterpret_cast<const float*>(psrc);
        Vector3 cp = to_canvas.point(Vector3{src[0], src[1], has_z ? src[2] : 0.0f});
        xform_pos[size_t(i) * 3 + 0] = cp.x;
        xform_pos[size_t(i) * 3 + 1] = cp.y;
        xform_pos[size_t(i) * 3 + 2] = cp.z;
    }

    write_multiplied_colors(d->mesh_data.find_channel(3), vc, cr->color, eff_a, mul_col.data());

    TransientStream streams[Mesh::kChannels];
    int sc = 0;
    streams[sc++] = {{gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0}, xform_pos.data(), 12,
                     uint32_t(vc)};
    streams[sc++] = {{gfx::Semantic::Color, 0, gfx::AttribFormat::Float32, 4, 0, 0}, mul_col.data(), 16, uint32_t(vc)};
    for (const CanvasMesh::Channel& c : d->mesh_data.channels) {
        if (c.ch == 0 || c.ch == 3 || c.data.empty() || sc >= Mesh::kChannels) continue;
        uint8_t idx = 0;
        gfx::Semantic sem = mesh_channel_semantic(c.ch, idx);
        uint32_t stride = uint32_t(gfx::attrib_format_bytes(c.format) * size_t(c.dim));
        if (size_t(vc) * stride > c.data.size()) continue;
        streams[sc++] = {{sem, idx, c.format, c.dim, 0, 0}, c.data.data(), stride, uint32_t(vc)};
    }

    // Scratch reused across draws (submit_transient_draw consumes it synchronously).
    static PropertySheet overrides;
    overrides.clear();
    if (bound_main) overrides.set_texture(up.main_tex, bound_main);
    if (bound_alpha) overrides.set_texture(up.alpha_tex, bound_alpha);
    for (const auto& st : d->secondary_textures)
        if (st.texture && !st.texture->is_destroyed()) overrides.set_texture(property_id(st.name), st.texture);

    if (cr->has_rect_clipping) {
        const float rect4[4] = {d->clip_rect.x, d->clip_rect.y, d->clip_rect.x + d->clip_rect.width,
                                d->clip_rect.y + d->clip_rect.height};
        overrides.set_vector(up.clip_rect, rect4);
        overrides.set_float(up.ui_soft_x, d->clipping_softness.x);
        overrides.set_float(up.ui_soft_y, d->clipping_softness.y);
    } else {
        const float huge[4] = {-32767.0f, -32767.0f, 32767.0f, 32767.0f};
        overrides.set_vector(up.clip_rect, huge);
        overrides.set_float(up.ui_soft_x, 0.0f);
        overrides.set_float(up.ui_soft_y, 0.0f);
    }

    bool drew = false;
    for (size_t s = 0; s < d->mesh_data.submeshes.size(); s++) {
        const CanvasMesh::SubMesh& sm = d->mesh_data.submeshes[s];
        if (sm.index_count == 0 || sm.data.empty()) continue;
        Material* mat = mats[std::min(s, mats.size() - 1)];
        if (!mat || mat->is_destroyed()) continue;

        // Alpha8 font textures (legacy UI.Text) use _TextureSampleAdd = (1,1,1,0) in UI/Default.
        Texture* eff_tex = bound_main;
        if (!eff_tex) {
            if (const PropValue* pv = mat->props.find(up.main_tex))
                if (Texture* t = pv->texture(); t && !t->is_destroyed()) eff_tex = t;
        }
        bool is_alpha8 = false;
        if (eff_tex && eff_tex->class_id == ClassID::Texture2D)
            is_alpha8 = (static_cast<Texture2D*>(eff_tex)->texture_format == fmt::tex::Alpha8);
        const float add[4] = {is_alpha8 ? 1.0f : 0.0f, is_alpha8 ? 1.0f : 0.0f, is_alpha8 ? 1.0f : 0.0f, 0.0f};
        overrides.set_vector(up.tex_sample_add, add);

        TransientDraw td;
        td.material = mat;
        td.override_props = &overrides;
        td.extra_keywords = extra_kw;
        td.world = canvas_to_world;
        td.streams = streams;
        td.stream_count = sc;
        td.indices = sm.data.data();
        td.index_count = sm.index_count;
        td.index32 = sm.index32;
        switch (sm.topology) {
            case 3: td.topology = gfx::Topology::Lines; break;
            case 4: td.topology = gfx::Topology::LineStrip; break;
            case 5: td.topology = gfx::Topology::Points; break;
            default: td.topology = gfx::Topology::Triangles; break;
        }
        td.camera_pass_only = false;  // UI/Default and TMP passes have no LightMode tag or use pass 0
        drew |= submit_transient_draw(td);
    }
    return drew;
}

void walk_canvas_node(GameObject* go, Canvas* drawing_canvas, const Matrix4& canvas_to_world,
                      const Matrix4& node_to_canvas, float parent_alpha, bool is_root_node,
                      int32_t& depth_counter, CanvasBatch& batch) {
    if (!go || go->is_destroyed() || !go->active_self()) return;

    // Check for nested Canvas on non-root nodes.
    if (!is_root_node) {
        for (Component* c : go->components) {
            if (c && !c->is_destroyed() && c->class_id == ClassID::Canvas) {
                auto* sub = static_cast<Canvas*>(c);
                // Disabled nested Canvas stops rendering its subtree; overrideSorting Canvas draws in its own batch.
                if (!sub->enabled || sub->override_sorting) return;
            }
        }
    }

    float local_alpha = parent_alpha;
    CanvasRenderer* cr = nullptr;
    for (Component* c : go->components) {
        if (!c || c->is_destroyed()) continue;
        if (c->class_id == ClassID::CanvasGroup) {
            auto* cg = static_cast<CanvasGroup*>(c);
            if (cg->enabled) {
                if (cg->ignore_parent_groups) local_alpha = std::clamp(cg->alpha, 0.0f, 1.0f);
                else local_alpha *= std::clamp(cg->alpha, 0.0f, 1.0f);
            }
        } else if (c->class_id == ClassID::CanvasRenderer) {
            cr = static_cast<CanvasRenderer*>(c);
        }
    }

    Transform* t = go->transform();
    bool pushed = false;
    if (cr && t) {
        cr->relative_depth = depth_counter;
        cr->absolute_depth = depth_counter++;
        pushed = draw_canvas_renderer(cr, node_to_canvas, canvas_to_world, local_alpha, false, &batch);
    }

    if (t) {
        for (Transform* ch : t->children) {
            if (ch && !ch->is_destroyed() && ch->game_object && ch->game_object->active_self()) {
                const Matrix4 child_to_canvas = compose_local_affine(node_to_canvas, ch);
                walk_canvas_node(ch->game_object, drawing_canvas, canvas_to_world, child_to_canvas, local_alpha, false,
                                 depth_counter, batch);
            }
        }
    }

    // Pop instruction (UnityEngine.UI.Mask clears stencil after drawing masked children), only if the push drew:
    // a culled Mask graphic (cullTransparentMesh with alpha 0, a destroyed material) never incremented the stencil.
    if (pushed && cr->has_pop_instruction && cr->data() && !cr->data()->pop_materials.empty()) {
        draw_canvas_renderer(cr, node_to_canvas, canvas_to_world, local_alpha, true, &batch);
    }
}

// --- Serialized factories & component makers -----------------------------------------------

struct CanvasData {
    u::PPtr game_object;
    uint8_t enabled = 1;
    int32_t render_mode = 0;
    u::PPtr camera;
    float plane_distance = 100.0f;
    bool pixel_perfect = false;
    bool receives_events = true;
    bool override_sorting = false;
    bool override_pixel_perfect = false;
    float sorting_bucket_size = 0.0f;
    bool vertex_color_gamma = false;
    int32_t additional_channels = 0;
    int32_t update_rt_standalone = 0;
    int32_t sorting_layer_id = 0;
    int16_t sorting_order = 0;
    int8_t target_display = 0;
};
const ser::Field kCanvasFields[] = {
    {"m_GameObject", ser::FieldKind::Struct, static_cast<uint32_t>(offsetof(CanvasData, game_object)), &u::PPtr::kFields},
    {"m_Enabled", ser::FieldKind::U8, static_cast<uint32_t>(offsetof(CanvasData, enabled)), nullptr, nullptr, true},
    {"m_RenderMode", ser::FieldKind::I32, static_cast<uint32_t>(offsetof(CanvasData, render_mode)), nullptr, nullptr, true},
    {"m_Camera", ser::FieldKind::Struct, static_cast<uint32_t>(offsetof(CanvasData, camera)), &u::PPtr::kFields, nullptr, true},
    {"m_PlaneDistance", ser::FieldKind::F32, static_cast<uint32_t>(offsetof(CanvasData, plane_distance)), nullptr, nullptr, true},
    {"m_PixelPerfect", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(CanvasData, pixel_perfect)), nullptr, nullptr, true},
    {"m_ReceivesEvents", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(CanvasData, receives_events)), nullptr, nullptr, true},
    {"m_OverrideSorting", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(CanvasData, override_sorting)), nullptr, nullptr, true},
    {"m_OverridePixelPerfect", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(CanvasData, override_pixel_perfect)), nullptr, nullptr, true},
    {"m_SortingBucketNormalizedSize", ser::FieldKind::F32, static_cast<uint32_t>(offsetof(CanvasData, sorting_bucket_size)), nullptr, nullptr, true},
    {"m_VertexColorAlwaysGammaSpace", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(CanvasData, vertex_color_gamma)), nullptr, nullptr, true},
    {"m_AdditionalShaderChannelsFlag", ser::FieldKind::I32, static_cast<uint32_t>(offsetof(CanvasData, additional_channels)), nullptr, nullptr, true},
    {"m_UpdateRectTransformForStandalone", ser::FieldKind::I32, static_cast<uint32_t>(offsetof(CanvasData, update_rt_standalone)), nullptr, nullptr, true},
    {"m_SortingLayerID", ser::FieldKind::I32, static_cast<uint32_t>(offsetof(CanvasData, sorting_layer_id)), nullptr, nullptr, true},
    {"m_SortingOrder", ser::FieldKind::I16, static_cast<uint32_t>(offsetof(CanvasData, sorting_order)), nullptr, nullptr, true},
    {"m_TargetDisplay", ser::FieldKind::I8, static_cast<uint32_t>(offsetof(CanvasData, target_display)), nullptr, nullptr, true},
};
const ser::FieldTable kCanvasTable = {"Canvas", kCanvasFields, sizeof(kCanvasFields) / sizeof(kCanvasFields[0])};

Object* load_canvas(ser::ObjectHandle h) {
    CanvasData d;
    if (!assets::db().load_into(h, kCanvasTable, &d)) return nullptr;
    auto* c = new Canvas();
    c->managed_class = render_classes().canvas;
    c->enabled = d.enabled != 0;
    c->render_mode = d.render_mode;
    c->plane_distance = d.plane_distance;
    c->pixel_perfect = d.pixel_perfect;
    c->receives_events = d.receives_events;
    c->override_sorting = d.override_sorting;
    c->override_pixel_perfect = d.override_pixel_perfect;
    c->normalized_sorting_grid_size = d.sorting_bucket_size;
    c->vertex_color_always_gamma_space = d.vertex_color_gamma;
    c->additional_shader_channels = d.additional_channels;
    c->update_rect_transform_for_standalone = d.update_rt_standalone;
    c->sorting_layer_id = d.sorting_layer_id;
    c->sorting_order = d.sorting_order;
    c->target_display = d.target_display;
    assets::adopt(h, c);
    c->world_camera = dynamic_cast<Camera*>(assets::load(h.file, d.camera));
    if (!d.game_object.null()) assets::load(h.file, d.game_object);
    return c;
}

struct CanvasGroupData {
    u::PPtr game_object;
    uint8_t enabled = 1;
    float alpha = 1.0f;
    bool interactable = true;
    bool blocks_raycasts = true;
    bool ignore_parent_groups = false;
};
const ser::Field kCanvasGroupFields[] = {
    {"m_GameObject", ser::FieldKind::Struct, static_cast<uint32_t>(offsetof(CanvasGroupData, game_object)), &u::PPtr::kFields},
    {"m_Enabled", ser::FieldKind::U8, static_cast<uint32_t>(offsetof(CanvasGroupData, enabled)), nullptr, nullptr, true},
    {"m_Alpha", ser::FieldKind::F32, static_cast<uint32_t>(offsetof(CanvasGroupData, alpha)), nullptr, nullptr, true},
    {"m_Interactable", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(CanvasGroupData, interactable)), nullptr, nullptr, true},
    {"m_BlocksRaycasts", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(CanvasGroupData, blocks_raycasts)), nullptr, nullptr, true},
    {"m_IgnoreParentGroups", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(CanvasGroupData, ignore_parent_groups)), nullptr, nullptr, true},
};
const ser::FieldTable kCanvasGroupTable = {"CanvasGroup", kCanvasGroupFields,
                                           sizeof(kCanvasGroupFields) / sizeof(kCanvasGroupFields[0])};

Object* load_canvas_group(ser::ObjectHandle h) {
    CanvasGroupData d;
    if (!assets::db().load_into(h, kCanvasGroupTable, &d)) return nullptr;
    auto* cg = new CanvasGroup();
    cg->managed_class = render_classes().canvas_group;
    cg->enabled = d.enabled != 0;
    cg->alpha = d.alpha;
    cg->interactable = d.interactable;
    cg->blocks_raycasts = d.blocks_raycasts;
    cg->ignore_parent_groups = d.ignore_parent_groups;
    assets::adopt(h, cg);
    if (!d.game_object.null()) assets::load(h.file, d.game_object);
    return cg;
}

struct CanvasRendererData {
    u::PPtr game_object;
    bool cull_transparent_mesh = true;
};
const ser::Field kCanvasRendererFields[] = {
    {"m_GameObject", ser::FieldKind::Struct, static_cast<uint32_t>(offsetof(CanvasRendererData, game_object)),
     &u::PPtr::kFields},
    {"m_CullTransparentMesh", ser::FieldKind::Bool,
     static_cast<uint32_t>(offsetof(CanvasRendererData, cull_transparent_mesh)), nullptr, nullptr, true},
};
const ser::FieldTable kCanvasRendererTable = {"CanvasRenderer", kCanvasRendererFields,
                                              sizeof(kCanvasRendererFields) / sizeof(kCanvasRendererFields[0])};

Object* load_canvas_renderer(ser::ObjectHandle h) {
    CanvasRendererData d;
    if (!assets::db().load_into(h, kCanvasRendererTable, &d)) return nullptr;
    auto* cr = new CanvasRenderer();
    cr->managed_class = render_classes().canvas_renderer;
    cr->cull_transparent_mesh = d.cull_transparent_mesh;
    assets::adopt(h, cr);
    if (!d.game_object.null()) assets::load(h.file, d.game_object);
    return cr;
}

Component* make_canvas() { return new Canvas(); }
Component* clone_canvas(const Component* src) {
    auto* s = static_cast<const Canvas*>(src);
    auto* d = new Canvas();
    d->enabled = s->enabled;
    d->render_mode = s->render_mode;
    d->world_camera = s->world_camera;
    d->plane_distance = s->plane_distance;
    d->pixel_perfect = s->pixel_perfect;
    d->receives_events = s->receives_events;
    d->override_sorting = s->override_sorting;
    d->override_pixel_perfect = s->override_pixel_perfect;
    d->normalized_sorting_grid_size = s->normalized_sorting_grid_size;
    d->vertex_color_always_gamma_space = s->vertex_color_always_gamma_space;
    d->additional_shader_channels = s->additional_shader_channels;
    d->update_rect_transform_for_standalone = s->update_rect_transform_for_standalone;
    d->sorting_layer_id = s->sorting_layer_id;
    d->sorting_order = s->sorting_order;
    d->target_display = s->target_display;
    d->scale_factor = s->scale_factor;
    d->reference_pixels_per_unit = s->reference_pixels_per_unit;
    return d;
}

Component* make_canvas_group() { return new CanvasGroup(); }
Component* clone_canvas_group(const Component* src) {
    auto* s = static_cast<const CanvasGroup*>(src);
    auto* d = new CanvasGroup();
    d->enabled = s->enabled;
    d->alpha = s->alpha;
    d->interactable = s->interactable;
    d->blocks_raycasts = s->blocks_raycasts;
    d->ignore_parent_groups = s->ignore_parent_groups;
    return d;
}

Component* make_canvas_renderer() { return new CanvasRenderer(); }
Component* clone_canvas_renderer(const Component* src) {
    auto* s = static_cast<const CanvasRenderer*>(src);
    auto* d = new CanvasRenderer();
    d->cull_transparent_mesh = s->cull_transparent_mesh;
    return d;
}

const bool g_ui_registered =
    (assets::register_factory(ClassID::Canvas, load_canvas),
     assets::register_factory(ClassID::CanvasGroup, load_canvas_group),
     assets::register_factory(ClassID::CanvasRenderer, load_canvas_renderer),
     player::register_component_maker("UnityEngine.Canvas", make_canvas, clone_canvas),
     player::register_component_maker("UnityEngine.CanvasGroup", make_canvas_group, clone_canvas_group),
     player::register_component_maker("UnityEngine.CanvasRenderer", make_canvas_renderer, clone_canvas_renderer),
     true);

}  // namespace

// --- Canvas --------------------------------------------------------------------------------

void Canvas::on_retire() {
    world_camera = nullptr;
    Behaviour::on_retire();  // unlinks from game_object->components
}

Canvas::~Canvas() {
    begin_destroy();
    if (!retired_) world_camera = nullptr;
}

Camera* Canvas::live_world_camera() const {
    return (world_camera && !world_camera->is_destroyed()) ? world_camera : nullptr;
}

Canvas* Canvas::root_canvas() const {
    const Canvas* best = this;
    Transform* t = game_object ? game_object->transform() : nullptr;
    for (Transform* p = t ? t->parent : nullptr; p && !p->is_destroyed(); p = p->parent) {
        if (!p->game_object || p->game_object->is_destroyed()) continue;
        for (Component* c : p->game_object->components) {
            if (c && !c->is_destroyed() && c->class_id == ClassID::Canvas) {
                best = static_cast<const Canvas*>(c);
                break;
            }
        }
    }
    return const_cast<Canvas*>(best);
}

Rect Canvas::pixel_rect() const {
    const Canvas* root = root_canvas();
    if (root->render_mode == 1) {
        if (Camera* cam = root->live_world_camera()) return camera_pixel_rect(cam);
    }
    int w = player::state.screen_width, h = player::state.screen_height;
    if (gfx::Device* dev = gfx::existing_device()) dev->backbuffer_size(w, h);
    return {0.0f, 0.0f, float(w), float(h)};
}

Vector2 Canvas::rendering_display_size() const {
    Rect r = pixel_rect();
    return {r.width, r.height};
}

int32_t Canvas::effective_sorting_layer_id() const {
    if (override_sorting || is_root_canvas()) return sorting_layer_id;
    return root_canvas()->sorting_layer_id;
}

int32_t Canvas::effective_sorting_order() const {
    if (override_sorting || is_root_canvas()) return sorting_order;
    return root_canvas()->sorting_order;
}

void Canvas::update_rect_transform(bool notify_dimensions_change) {
    if (!is_root_canvas() || render_mode == 2 || !game_object || game_object->is_destroyed()) return;
    Transform* t = game_object->transform();
    auto* rt = (t && t->class_id == ClassID::RectTransform) ? static_cast<RectTransform*>(t) : nullptr;
    if (!rt) return;

    const float sf = scale_factor > 1e-5f ? scale_factor : 1.0f;
    Rect pr = pixel_rect();
    if (pr.width <= 0.0f || pr.height <= 0.0f) return;
    const float w = pr.width / sf;
    const float h = pr.height / sf;

    rt->anchor_min = {0.0f, 0.0f};
    rt->anchor_max = {0.0f, 0.0f};
    rt->pivot = {0.5f, 0.5f};
    rt->size_delta = {w, h};

    Camera* cam = (render_mode == 1) ? live_world_camera() : nullptr;
    if (cam) {
        float frustum_h = cam->orthographic
                              ? (2.0f * cam->orthographic_size)
                              : (2.0f * plane_distance * std::tan(cam->field_of_view * 0.5f * 3.14159265358979f / 180.0f));
        float world_scale = h > 1e-5f ? (frustum_h / h) : 1.0f;
        Transform* ct = cam->game_object ? cam->game_object->transform() : nullptr;
        Vector3 cam_pos = ct ? ct->position() : Vector3{0, 0, 0};
        Quaternion cam_rot = ct ? ct->rotation() : Quaternion{0, 0, 0, 1};
        Vector3 fwd = rotate(cam_rot, Vector3{0, 0, 1});
        // A camera inside the canvas's own hierarchy moves with the canvas: placing the canvas in front of it again
        // every frame would push both away each frame (and a camera that follows a target under the canvas with
        // damping, as Cinemachine does, into growing oscillation). The canvas stays where it is, sized for the camera.
        bool camera_inside = false;
        for (Transform* p = ct; p && !camera_inside; p = p->parent) camera_inside = p == rt;
        if (!camera_inside) {
            rt->set_position({cam_pos.x + fwd.x * plane_distance, cam_pos.y + fwd.y * plane_distance,
                              cam_pos.z + fwd.z * plane_distance});
            rt->set_rotation(cam_rot);
        }
        Vector3 ps = rt->parent ? rt->parent->lossy_scale() : Vector3{1, 1, 1};
        rt->local_scale = {ps.x != 0.0f ? world_scale / ps.x : world_scale,
                           ps.y != 0.0f ? world_scale / ps.y : world_scale,
                           ps.z != 0.0f ? world_scale / ps.z : world_scale};
    } else {
        rt->set_position({pr.x + pr.width * 0.5f, pr.y + pr.height * 0.5f, 0.0f});
        rt->set_rotation({0, 0, 0, 1});
        Vector3 ps = rt->parent ? rt->parent->lossy_scale() : Vector3{1, 1, 1};
        rt->local_scale = {ps.x != 0.0f ? sf / ps.x : sf, ps.y != 0.0f ? sf / ps.y : sf,
                           ps.z != 0.0f ? sf / ps.z : sf};
    }

    const bool changed = (std::fabs(w - last_driven_w) > 1e-3f || std::fabs(h - last_driven_h) > 1e-3f);
    last_driven_w = w;
    last_driven_h = h;
    if (changed && notify_dimensions_change) notify_subtree_dimensions_change(game_object);
}

void rect_transform_resized(RectTransform* rt, const Rect& before) {
    if (!rt || rt->is_destroyed() || !rt->game_object || !player::active_in_hierarchy(rt->game_object)) return;
    const Rect after = rt->rect();
    std::vector<int32_t> ids;
    collect_resized_mb_ids(rt, after.width - before.width, after.height - before.height, false, ids);
    send_dimensions_change(ids);
}

void set_dimensions_change_observer_for_test(DimensionsChangeObserver observer) { g_dimensions_observer = observer; }

void rect_transform_animated(RectTransform* rt) {
    if (!rt || rt->is_destroyed()) return;
    for (const auto& e : g_animated_rects)
        if (e.first == rt->instance_id) return;
    g_animated_rects.push_back({rt->instance_id, rt->rect()});
}

void flush_animated_rect_transforms() {
    if (g_animated_rects.empty()) return;
    const std::vector<std::pair<int32_t, Rect>> pending = std::move(g_animated_rects);
    g_animated_rects.clear();
    for (const auto& e : pending) {
        Object* o = find_object(e.first);
        if (o && o->class_id == ClassID::RectTransform) rect_transform_resized(static_cast<RectTransform*>(o), e.second);
    }
}

// --- CanvasRenderer ------------------------------------------------------------------------

void CanvasRenderer::on_retire() {
    clear();
    Component::on_retire();
}

CanvasRenderer::~CanvasRenderer() {
    begin_destroy();
    if (!retired_) clear();
}

void CanvasRenderer::set_mesh(Mesh* m) {
    Mesh* live = (m && !m->is_destroyed()) ? m : nullptr;
    if (!live) {
        if (data_) {
            data_->source_mesh = nullptr;
            data_->mesh_data.clear();
        }
        return;
    }
    Data& d = ensure_data();
    d.source_mesh = live;
    d.mesh_data.clear();
    if (d.source_mesh->vertex_count() <= 0 || d.source_mesh->submesh_count() <= 0) return;

    d.mesh_data.vertex_count = d.source_mesh->vertex_count();
    for (int ch = 0; ch < Mesh::kChannels; ch++) {
        const MeshBlob* b = d.source_mesh->channel(ch);
        if (!b || !b->size || (b->flags & MeshBlob::kNoCpuData)) continue;
        CanvasMesh::Channel out;
        out.ch = ch;
        out.format = b->format;
        out.dim = b->dim;
        out.data.assign(b->data(), b->data() + b->size);
        d.mesh_data.channels.push_back(std::move(out));
    }
    for (int s = 0; s < d.source_mesh->submesh_count(); s++) {
        const MeshBlob* ib = d.source_mesh->indices(s);
        if (!ib || !ib->size || (ib->flags & MeshBlob::kNoCpuData)) continue;
        CanvasMesh::SubMesh sm;
        sm.topology = d.source_mesh->topology(s);
        sm.base_vertex = d.source_mesh->base_vertex(s);
        if (sm.topology == 2) {
            // Convert quads to triangles.
            uint32_t quads = ib->count() / 4;
            sm.topology = 0;
            sm.index32 = (ib->format == gfx::AttribFormat::UInt32);
            sm.index_count = quads * 6;
            size_t is = sm.index32 ? 4 : 2;
            sm.data.resize(size_t(sm.index_count) * is);
            size_t o = 0;
            for (uint32_t q = 0; q < quads; q++) {
                for (uint32_t k : {0u, 1u, 2u, 0u, 2u, 3u}) {
                    std::memcpy(sm.data.data() + o, ib->data() + size_t(q * 4 + k) * is, is);
                    o += is;
                }
            }
        } else {
            sm.index32 = (ib->format == gfx::AttribFormat::UInt32);
            sm.index_count = ib->count();
            sm.data.assign(ib->data(), ib->data() + ib->size);
        }
        d.mesh_data.submeshes.push_back(std::move(sm));
    }
}

void CanvasRenderer::clear() {
    has_pop_instruction = false;
    if (data_) {
        if (!has_rect_clipping && data_->clipping_softness.x == 0 && data_->clipping_softness.y == 0) {
            data_.reset();
        } else {
            data_->source_mesh = nullptr;
            data_->mesh_data.clear();
            data_->materials.clear();
            data_->pop_materials.clear();
            data_->texture = nullptr;
            data_->alpha_texture = nullptr;
            data_->secondary_textures.clear();
        }
    }
}

float CanvasRenderer::inherited_alpha() const { return compute_inherited_alpha(game_object); }

// --- Default UI materials ------------------------------------------------------------------

namespace {
// Created on first use. forget_material_in_ui() clears a default when it retires (scene unload or
// UnloadUnusedAssets can retire it) so the next call makes a new one; `tried` stops retrying a missing shader.
struct DefaultMaterial {
    Material* m = nullptr;
    bool tried = false;
};
DefaultMaterial g_default_ui;
DefaultMaterial g_default_ui_etc1;

Material* default_material(DefaultMaterial& d, const char* shader, const char* fallback, const char* name) {
    if (!d.tried) {
        d.tried = true;
        d.m = make_builtin_material(shader, fallback, name);
    }
    return d.m;
}
}  // namespace

Material* default_canvas_material() {
    return default_material(g_default_ui, "UI/Default", "Sprites/Default", "Default UI Material");
}

Material* default_canvas_etc1_material() {
    return default_material(g_default_ui_etc1, "UI/DefaultETC1", "UI/Default", "Default ETC1 UI Material");
}

Material* default_canvas_text_material() { return default_canvas_material(); }

// --- Per-frame canvas lifecycle & drawing --------------------------------------------------

ClassCache<Canvas>::Snapshot cached_canvases() {
    static ClassCache<Canvas> cache(ClassID::Canvas);
    return cache.get_filtered(
        [](const Canvas* c) {
            return c && !c->persistent_asset && (!c->game_object || !c->game_object->persistent_asset);
        },
        [](const Canvas* a, const Canvas* b) { return a->creation < b->creation; });
}

void prepare_canvases() {
    flush_animated_rect_transforms();  // anything animated after the animation passes flushed theirs
    auto all = cached_canvases();
    if (all->empty()) return;

    // 1. Drive root Canvas RectTransforms before CanvasScaler runs so pixelRect/rect are valid.
    for (Canvas* c : *all)
        if (live_active_canvas(c) && c->is_root_canvas()) c->update_rect_transform(true);

    // 2. CanvasScaler.Handle runs on preWillRenderCanvases and sets scaleFactor.
    invoke_canvas_static_event("SendPreWillRenderCanvases", "preWillRenderCanvases");

    // 3. Re-drive root Canvas RectTransforms with the new scaleFactor before Layout/Graphic rebuild!
    all = cached_canvases();
    for (Canvas* c : *all)
        if (live_active_canvas(c) && c->is_root_canvas()) c->update_rect_transform(true);

    // 4. CanvasUpdateRegistry.PerformUpdate rebuilds layouts, UI.Image/RawImage, and TextMeshProUGUI!
    invoke_canvas_static_event("SendWillRenderCanvases", "willRenderCanvases");

    // 5. Final refresh in case a callback changed camera/scaleFactor.
    all = cached_canvases();
    for (Canvas* c : *all)
        if (live_active_canvas(c) && c->is_root_canvas()) c->update_rect_transform(false);
}

std::vector<Canvas*> canvases_for_camera(Camera* cam) {
    std::vector<Canvas*> out;
    if (!cam || cam->is_destroyed()) return out;
    const auto all = cached_canvases();
    if (all->empty()) return out;
    const uint32_t mask = cam->culling_mask;
    for (Canvas* c : *all) {
        if (!c->enabled || c->is_destroyed() || c->persistent_asset) continue;
        GameObject* go = c->game_object;
        if (!go || go->is_destroyed() || go->persistent_asset) continue;
        if (!((mask >> (go->layer & 31)) & 1u)) continue;
        if (!player::active_in_hierarchy(go)) continue;
        Canvas* root = c->root_canvas();
        if (!root) continue;
        if (c != root && !c->override_sorting) continue;
        if (root->render_mode == 1) {
            if (root->live_world_camera() != cam) continue;
        } else if (root->render_mode != 2) {
            continue;
        }
        out.push_back(c);
    }
    return out;
}

void draw_canvas_tree(Canvas* canvas, bool is_overlay, uint32_t camera_culling_mask) {
    if (!live_active_canvas(canvas)) return;
    (void)camera_culling_mask;
    Canvas* root = canvas->root_canvas();
    Transform* root_t = root && root->game_object ? root->game_object->transform() : nullptr;
    if (!root_t) return;

    // UI/Default uses ZTest [unity_GUIZTestMode]: Always (8) for Overlay, LessEqual (4) for Camera/World.
    global_properties().set_float(ui_props().gui_ztest, is_overlay ? 8.0f : 4.0f);

    Matrix4 canvas_to_world = transform_local_to_world(root_t);
    Matrix4 start_to_canvas = Matrix4::identity();
    if (canvas != root) {
        Transform* canvas_t = canvas->game_object ? canvas->game_object->transform() : nullptr;
        if (canvas_t) start_to_canvas = canvas_to_world.inverse() * transform_local_to_world(canvas_t);
    }
    float parent_alpha = 1.0f;
    if (canvas->game_object->transform() && canvas->game_object->transform()->parent &&
        canvas->game_object->transform()->parent->game_object) {
        parent_alpha = compute_inherited_alpha(canvas->game_object->transform()->parent->game_object);
    }
    static CanvasBatch shared_batch;
    static bool batch_busy = false;
    CanvasBatch own_batch;
    const bool use_shared = !batch_busy;
    CanvasBatch& batch = use_shared ? shared_batch : own_batch;
    struct Release {
        bool active;
        ~Release() {
            if (active) batch_busy = false;
        }
    } release{use_shared};
    batch_busy = true;
    batch.clear_data();
    int32_t depth = 0;
    walk_canvas_node(canvas->game_object, canvas, canvas_to_world, start_to_canvas, parent_alpha, true, depth, batch);
    flush_canvas_batch(batch, canvas_to_world);
}

void render_overlay_canvases() {
    const auto all = cached_canvases();
    if (all->empty()) return;

    std::vector<Canvas*> overlays;
    for (Canvas* c : *all) {
        if (!live_active_canvas(c)) continue;
        if (!c->is_root_canvas() && !c->override_sorting) continue;
        if (!canvas_is_overlay(c)) continue;
        overlays.push_back(c);
    }
    if (overlays.empty()) return;

    std::stable_sort(overlays.begin(), overlays.end(), [](const Canvas* a, const Canvas* b) {
        int32_t oa = a->effective_sorting_order();
        int32_t ob = b->effective_sorting_order();
        if (oa != ob) return oa < ob;
        return a->creation < b->creation;
    });

    gfx::Device* dev = device();
    if (!dev) return;
    int bw = 0, bh = 0;
    dev->backbuffer_size(bw, bh);
    if (bw <= 0 || bh <= 0) return;

    RenderTexture* saved_active = active_target();
    Matrix4 saved_v, saved_p, saved_w;
    get_render_matrices(saved_v, saved_p, saved_w);

    set_active_target(nullptr);
    set_render_matrices(Matrix4::identity(), Matrix4::ortho(0.0f, float(bw), 0.0f, float(bh), -10000.0f, 10000.0f),
                        Matrix4::identity());

    int32_t order = 0;
    for (Canvas* c : overlays) {
        c->render_order = order++;
        draw_canvas_tree(c, true, 0xffffffffu);
    }

    set_render_matrices(saved_v, saved_p, saved_w);
    if (saved_active && !saved_active->is_destroyed()) set_active_target(saved_active);
}

// --- Reference cleanup ---------------------------------------------------------------------

bool rect_contains_screen_point(const RectTransform* rt, const Vector2& sp, const Camera* cam, const Vector4& padding) {
    if (!rt) return false;
    Vector3 origin, dir;
    if (cam) {
        camera_screen_point_to_ray(cam, sp.x, sp.y, origin, dir);
    } else {
        origin = {sp.x, sp.y, -100.0f};
        dir = {0, 0, 1};
    }
    const Matrix4 to_local = transform_world_to_local(rt);
    const Vector3 o = to_local.point(origin);
    const Vector3 tip = to_local.point({origin.x + dir.x, origin.y + dir.y, origin.z + dir.z});
    const Vector3 d{tip.x - o.x, tip.y - o.y, tip.z - o.z};
    if (std::fabs(d.z) < 1e-6f) return false;
    const float t = -o.z / d.z;
    if (t < 0.0f) return false;
    const float x = o.x + d.x * t, y = o.y + d.y * t;
    Rect r = rt->rect();
    r.x += padding.x;
    r.y += padding.y;
    r.width -= padding.x + padding.z;
    r.height -= padding.y + padding.w;
    return x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height;
}

void forget_texture_in_ui(const Texture* t) {
    if (!t) return;
    for (Object* o : objects_of_class_raw(ClassID::CanvasRenderer)) {
        auto* cr = static_cast<CanvasRenderer*>(o);
        if (!cr->data_) continue;
        if (cr->data_->texture == t) cr->data_->texture = nullptr;
        if (cr->data_->alpha_texture == t) cr->data_->alpha_texture = nullptr;
        for (auto& st : cr->data_->secondary_textures)
            if (st.texture == t) st.texture = nullptr;
    }
}

void forget_material_in_ui(const Material* m) {
    if (!m) return;
    for (DefaultMaterial* d : {&g_default_ui, &g_default_ui_etc1})
        if (d->m == m) *d = DefaultMaterial{};
    for (Object* o : objects_of_class_raw(ClassID::CanvasRenderer)) {
        auto* cr = static_cast<CanvasRenderer*>(o);
        if (!cr->data_) continue;
        for (Material*& slot : cr->data_->materials)
            if (slot == m) slot = nullptr;
        for (Material*& slot : cr->data_->pop_materials)
            if (slot == m) slot = nullptr;
    }
}

void forget_mesh_in_ui(const Mesh* m) {
    if (!m) return;
    for (Object* o : objects_of_class_raw(ClassID::CanvasRenderer)) {
        auto* cr = static_cast<CanvasRenderer*>(o);
        if (cr->data_ && cr->data_->source_mesh == m) cr->data_->source_mesh = nullptr;
    }
}

void forget_camera_in_ui(const Camera* c) {
    if (!c) return;
    for (Object* o : objects_of_class_raw(ClassID::Canvas)) {
        auto* cv = static_cast<Canvas*>(o);
        if (cv->world_camera == c) cv->world_camera = nullptr;
    }
}

}  // namespace radical::render
