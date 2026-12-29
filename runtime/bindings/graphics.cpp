// Icalls of Graphics (DrawMesh, DrawMeshNow, Blit), GraphicsSettings, CommandBuffer,
// GraphicsFence, ComputeShader, and ComputeBuffer.
#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "assets/settings.h"
#include "bindings/direct.h"
#include "bindings/marshal.h"
#include "core/log.h"
#include "core/native_handle_table.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/camera_blits.h"
#include "render/formats.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/sprite.h"
#include "render/texture_pack.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using namespace radical::render;
using managed::ManagedSpanWrapper;

namespace radical::render {
MaterialPropertyBlock* property_block(intptr_t p);  // bindings/material.cpp
intptr_t property_block_m_ptr(Il2CppObject* self);  // bindings/material.cpp
}

// Matrix4x4.TRS: native in Unity 6. Here because every sprite T2D draws is placed with it.
RADICAL_ICALL("UnityEngine.Matrix4x4::TRS_Injected(UnityEngine.Vector3&,UnityEngine.Quaternion&,UnityEngine.Vector3&,UnityEngine.Matrix4x4&)",
              void, matrix4x4_trs, (const Vector3* pos, const Quaternion* q, const Vector3* s, Matrix4* ret)) {
    *ret = Matrix4::trs(*pos, *q, *s);
}

RADICAL_ICALL("UnityEngine.Graphics::Internal_GetMaxDrawMeshInstanceCount()", int32_t, graphics_max_instance_count, ()) {
    return 1023;
}

namespace {
// Unity 2020 and Unity 6 both lay out RenderBuffer as an instance ID followed by an IntPtr.
// Managed code can keep copies across Release, destruction and pool reuse. Put an opaque
// generation in m_BufferPtr with the low bit identifying the attachment.
struct RenderBuffer {
    int32_t instance_id;
    uintptr_t token;
};
static_assert(offsetof(RenderBuffer, token) == sizeof(uintptr_t));
static_assert(sizeof(RenderBuffer) == 2 * sizeof(uintptr_t));

bool simple_target(const RenderTexture* rt) {
    return rt && rt->dimension == 2 && rt->volume_depth == 1 && rt->msaa == 1 && rt->color_format != fmt::None &&
           (!rt->temporary || rt->temporary_in_use);
}

RenderBuffer render_buffer(intptr_t self, bool depth) {
    auto* rt = object_cast<RenderTexture>(self);
    if (!simple_target(rt)) return {};
    flush_deferred_blit_for(rt);
    if ((rt->released || !rt->attachments_ready()) && !rt->create()) return {};
    if (!rt->buffer_token) {
        static uintptr_t next = 0;
        next += 2;
        if (!next) next = 2;
        rt->buffer_token = next;
    }
    // Even a target without a depth attachment passes its own depthBuffer to SetRenderTarget.
    return {rt->instance_id, rt->buffer_token | uintptr_t(depth)};
}
}  // namespace

RADICAL_ICALL("UnityEngine.RenderTexture::GetColorBuffer_Injected(System.IntPtr,UnityEngine.RenderBuffer&)", void,
              render_texture_color_buffer, (intptr_t self, RenderBuffer* out)) {
    *out = render_buffer(self, false);
}

RADICAL_ICALL("UnityEngine.RenderTexture::GetDepthBuffer_Injected(System.IntPtr,UnityEngine.RenderBuffer&)", void,
              render_texture_depth_buffer, (intptr_t self, RenderBuffer* out)) {
    *out = render_buffer(self, true);
}

RADICAL_DIRECT_VOID1("UnityEngine.RenderTexture::GetColorBuffer_Injected(UnityEngine.RenderBuffer&)",
                     render_texture_color_buffer_direct, render_texture_color_buffer, RenderBuffer*)
RADICAL_DIRECT_VOID1("UnityEngine.RenderTexture::GetDepthBuffer_Injected(UnityEngine.RenderBuffer&)",
                     render_texture_depth_buffer_direct, render_texture_depth_buffer, RenderBuffer*)

RADICAL_ICALL("UnityEngine.Graphics::Internal_SetRTSimple_Injected(UnityEngine.RenderBuffer&,UnityEngine.RenderBuffer&,System.Int32,UnityEngine.CubemapFace,System.Int32)",
              void, graphics_set_rt_simple,
              (const RenderBuffer* color, const RenderBuffer* depth, int32_t mip, int32_t face, int32_t slice)) {
    // The device binds one whole 2D target. Never turn a default, stale or mixed pair into a screen bind.
    if (!color || !depth || color->instance_id != depth->instance_id || mip != 0 || face != -1 || slice != 0) return;
    auto* rt = fast_object_cast<RenderTexture>(find_object(color->instance_id));
    if (!simple_target(rt) || !rt->buffer_token || color->token != rt->buffer_token ||
        depth->token != (rt->buffer_token | 1)) return;
    if (!rt->color || (rt->depth_format != fmt::None && !rt->depth)) return;
    set_active_target(rt);
}

RADICAL_ICALL("UnityEngine.Graphics::Internal_SetNullRT()", void, graphics_set_null_rt, ()) {
    set_active_target(nullptr);
}

RADICAL_ICALL("UnityEngine.Graphics::Internal_SetMRTSimple_Injected(UnityEngine.RenderBuffer[],UnityEngine.RenderBuffer&,System.Int32,UnityEngine.CubemapFace,System.Int32)",
              void, graphics_set_mrt_simple,
              (Il2CppArray* color_buffers, const RenderBuffer* depth, int32_t mip, int32_t face, int32_t slice)) {
    if (!color_buffers || !depth || il2cpp::il2cpp_array_length(color_buffers) == 0) return;
    const auto* colors = static_cast<const RenderBuffer*>(managed::array_data(color_buffers));
    if (colors) graphics_set_rt_simple(&colors[0], depth, mip, face, slice);
}

RADICAL_ICALL("UnityEngine.Graphics::Internal_DrawMesh_Injected(System.IntPtr,System.Int32,UnityEngine.Matrix4x4&,System.IntPtr,System.Int32,System.IntPtr,System.IntPtr,UnityEngine.Rendering.ShadowCastingMode,System.Boolean,System.IntPtr,UnityEngine.Rendering.LightProbeUsage,System.IntPtr)",
              void, graphics_draw_mesh,
              (intptr_t mesh, int32_t submesh, const Matrix4* matrix, intptr_t material, int32_t layer, intptr_t camera,
               intptr_t props, int32_t cast_shadows, bool receive_shadows, intptr_t probe_anchor, int32_t light_probe_usage,
               intptr_t lppv)) {
    queue_mesh(object_cast<Mesh>(mesh), submesh, *matrix, object_cast<Material>(material), layer, object_cast<Camera>(camera),
               property_block(props), cast_shadows, receive_shadows);
}

RADICAL_ICALL("UnityEngine.Graphics::Internal_DrawMesh_Injected(UnityEngine.Mesh,System.Int32,UnityEngine.Matrix4x4&,UnityEngine.Material,System.Int32,UnityEngine.Camera,UnityEngine.MaterialPropertyBlock,UnityEngine.Rendering.ShadowCastingMode,System.Boolean,UnityEngine.Transform,UnityEngine.Rendering.LightProbeUsage,UnityEngine.LightProbeProxyVolume)",
              void, graphics_draw_mesh_direct,
              (Il2CppObject* mesh, int32_t submesh, const Matrix4* matrix, Il2CppObject* material, int32_t layer,
               Il2CppObject* camera, Il2CppObject* props, int32_t cast_shadows, bool receive_shadows,
               Il2CppObject* probe_anchor, int32_t light_probe_usage, Il2CppObject* lppv)) {
    if (!matrix) return;
    graphics_draw_mesh(managed::cached_ptr(mesh), submesh, matrix, managed::cached_ptr(material), layer,
                       managed::cached_ptr(camera), property_block_m_ptr(props), cast_shadows, receive_shadows,
                       managed::cached_ptr(probe_anchor), light_probe_usage, managed::cached_ptr(lppv));
}

namespace {
struct InternalDrawTextureArgs {
    Rect screen_rect;
    Rect source_rect;
    int32_t left_border;
    int32_t right_border;
    int32_t top_border;
    int32_t bottom_border;
    Color left_border_color;
    Color right_border_color;
    Color top_border_color;
    Color bottom_border_color;
    Color color;
    Vector4 border_widths;
    Vector4 corner_radiuses;
    uint8_t smooth_corners;
    int32_t pass;
    Il2CppObject* texture;
    Il2CppObject* mat;
};
}  // namespace

RADICAL_ICALL("UnityEngine.Graphics::Internal_DrawTexture(UnityEngine.Internal_DrawTextureArguments&)", void,
              graphics_draw_texture, (const InternalDrawTextureArgs* args)) {
    if (!args || !args->texture || !args->mat) return;
    Material* mat = object_cast<Material>(managed::cached_ptr(args->mat));
    Texture* tex = object_cast<Texture>(managed::cached_ptr(args->texture));
    if (!mat || !tex) return;
    static const int32_t main_tex_id = property_id("_MainTex");
    bool had_prev = false;
    PropValue prev_val{};
    if (const PropValue* v = mat->props.find(main_tex_id)) {
        had_prev = true;
        prev_val = *v;
    }
    mat->props.set_texture(main_tex_id, tex);
    int32_t first_pass = 0;
    int32_t last_pass = 1;
    if (args->pass >= 0) {
        first_pass = args->pass;
        last_pass = args->pass + 1;
    } else if (mat->shader && mat->shader->data) {
        if (const SubShader* sub = mat->shader->data->active(); sub && !sub->passes.empty())
            last_pass = int32_t(sub->passes.size());
    }
    const Rect& sr = args->screen_rect;
    const Rect& uv = args->source_rect;
    for (int32_t p = first_pass; p < last_pass; ++p) {
        if (!set_pass(mat, p)) continue;
        gl_begin(7);  // GL.QUADS
        gl_color(args->color);
        gl_texcoord(uv.x, uv.y + uv.height, 0.0f);
        gl_vertex(sr.x, sr.y, 0.0f);
        gl_texcoord(uv.x + uv.width, uv.y + uv.height, 0.0f);
        gl_vertex(sr.x + sr.width, sr.y, 0.0f);
        gl_texcoord(uv.x + uv.width, uv.y, 0.0f);
        gl_vertex(sr.x + sr.width, sr.y + sr.height, 0.0f);
        gl_texcoord(uv.x, uv.y, 0.0f);
        gl_vertex(sr.x, sr.y + sr.height, 0.0f);
        gl_end();
    }
    if (had_prev) mat->props.set_value(main_tex_id, prev_val);
    else mat->props.erase(main_tex_id);
}

RADICAL_ICALL("UnityEngine.Graphics::CopyTexture_Slice(UnityEngine.Texture,System.Int32,System.Int32,UnityEngine.Texture,System.Int32,System.Int32)",
              void, graphics_copy_texture_slice,
              (Il2CppObject* src, int32_t src_element, int32_t src_mip, Il2CppObject* dst, int32_t dst_element,
               int32_t dst_mip)) {
    if (src_element != 0 || src_mip != 0 || dst_element != 0 || dst_mip != 0) return;
    Texture* s = object_cast<Texture>(managed::cached_ptr(src));
    Texture* d = object_cast<Texture>(managed::cached_ptr(dst));
    if (!s || !d || s == d) return;
    if (auto* d_rt = fast_object_cast<RenderTexture>(d)) {
        RenderTexture* prev_rt = active_target();
        blit(s, d_rt, nullptr, -1);
        set_active_target(prev_rt);
        return;
    }
    if (auto* s2 = fast_object_cast<Texture2D>(s); s2) {
        if (auto* d2 = fast_object_cast<Texture2D>(d); d2 && s2->width == d2->width && s2->height == d2->height) {
            if (s2->is_readable() && d2->readable) {
                std::vector<uint8_t> rgba;
                if (s2->read_rgba8(0, 0, s2->width, s2->height, rgba)) {
                    if (d2->pack_source >= 0) {
                        texture_pack::stand_in_gone(d2);
                        d2->pack_source = -1;
                    }
                    d2->revoke_prewarm_eviction();
                    d2->clear_stored();
                    d2->texture_format = fmt::tex::RGBA32;
                    d2->pixel_format = gfx::Format::RGBA8;
                    d2->pixels = std::move(rgba);
                    d2->pixels_level = 0;
                    d2->pixels_have_mips = false;
                    d2->dirty = true;
                    bump_texture_state_generation();
                    return;
                }
            }
        }
    }
    if (gfx::Device* dev = device()) {
        gfx::Texture* sg = s->gpu();
        gfx::Texture* dg = d->gpu();
        if (sg && dg && sg->desc.width == dg->desc.width && sg->desc.height == dg->desc.height &&
            sg->desc.format == dg->desc.format) {
            dev->copy_texture(sg, dg);
        }
    }
}

RADICAL_ICALL("UnityEngine.Graphics::ClearRandomWriteTargets()", void, graphics_clear_random_write_targets, ()) {}

RADICAL_ICALL("UnityEngine.Graphics::Internal_SetRandomWriteTargetBuffer(System.Int32,UnityEngine.ComputeBuffer,System.Boolean)",
              void, graphics_set_random_write_target_buffer,
              (int32_t index, Il2CppObject* uav, bool preserve_counter_value)) {
    (void)index;
    (void)uav;
    (void)preserve_counter_value;
}

RADICAL_ICALL("UnityEngine.Graphics::Internal_DrawProceduralIndirectNow(UnityEngine.MeshTopology,UnityEngine.ComputeBuffer,System.Int32)",
              void, graphics_draw_procedural_indirect_now,
              (int32_t topology, Il2CppObject* buffer_with_args, int32_t args_offset)) {
    (void)topology;
    (void)buffer_with_args;
    (void)args_offset;
}

RADICAL_ICALL("UnityEngine.Graphics::Internal_DrawMeshNow1_Injected(System.IntPtr,System.Int32,UnityEngine.Vector3&,UnityEngine.Quaternion&)",
              void, graphics_draw_mesh_now1, (intptr_t mesh, int32_t submesh, const Vector3* pos, const Quaternion* rot)) {
    draw_mesh_now(object_cast<Mesh>(mesh), submesh, Matrix4::trs(*pos, *rot, Vector3{1, 1, 1}));
}

RADICAL_ICALL("UnityEngine.Graphics::Internal_DrawMeshNow2_Injected(System.IntPtr,System.Int32,UnityEngine.Matrix4x4&)", void,
              graphics_draw_mesh_now2, (intptr_t mesh, int32_t submesh, const Matrix4* matrix)) {
    draw_mesh_now(object_cast<Mesh>(mesh), submesh, *matrix);
}

RADICAL_DIRECT_VOID3(
    "UnityEngine.Graphics::Internal_DrawMeshNow1_Injected(UnityEngine.Mesh,System.Int32,UnityEngine.Vector3&,UnityEngine.Quaternion&)",
    graphics_draw_mesh_now1_direct, graphics_draw_mesh_now1, int32_t, const Vector3*, const Quaternion*)
RADICAL_DIRECT_VOID2(
    "UnityEngine.Graphics::Internal_DrawMeshNow2_Injected(UnityEngine.Mesh,System.Int32,UnityEngine.Matrix4x4&)",
    graphics_draw_mesh_now2_direct, graphics_draw_mesh_now2, int32_t, const Matrix4*)

RADICAL_ICALL("UnityEngine.Graphics::Blit2_Injected(System.IntPtr,System.IntPtr)", void, graphics_blit2,
              (intptr_t source, intptr_t dest)) {
    blit(object_cast<Texture>(source), object_cast<RenderTexture>(dest), nullptr, -1);
}

RADICAL_ICALL("UnityEngine.Graphics::Internal_BlitMaterial5_Injected(System.IntPtr,System.IntPtr,System.IntPtr,System.Int32,System.Boolean)",
              void, graphics_blit_material5, (intptr_t source, intptr_t dest, intptr_t mat, int32_t pass, bool set_rt)) {
    RenderTexture* saved = active_target();
    blit(object_cast<Texture>(source), object_cast<RenderTexture>(dest), object_cast<Material>(mat), pass);
    if (!set_rt) set_active_target(saved);
}

RADICAL_DIRECT_SET_OBJ("UnityEngine.Graphics::Blit2(UnityEngine.Texture,UnityEngine.RenderTexture)",
                       graphics_blit2_direct, graphics_blit2)

RADICAL_ICALL("UnityEngine.Graphics::Internal_BlitMaterial5(UnityEngine.Texture,UnityEngine.RenderTexture,UnityEngine.Material,System.Int32,System.Boolean)",
              void, graphics_blit_material5_direct,
              (Il2CppObject* source, Il2CppObject* dest, Il2CppObject* mat, int32_t pass, bool set_rt)) {
    graphics_blit_material5(managed::cached_ptr(source), managed::cached_ptr(dest), managed::cached_ptr(mat), pass, set_rt);
}

// Graphics.BlitMultiTap (its managed side throws on an empty offsets list). The destination's depth slice of the
// 5-argument form is ignored, as Radical's other blits do.
RADICAL_ICALL("UnityEngine.Graphics::Internal_BlitMultiTap4_Injected(System.IntPtr,System.IntPtr,System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, graphics_blit_multi_tap4, (intptr_t source, intptr_t dest, intptr_t mat, ManagedSpanWrapper* offsets)) {
    blit_multi_tap(object_cast<Texture>(source), object_cast<RenderTexture>(dest), object_cast<Material>(mat),
                   offsets ? static_cast<const Vector2*>(offsets->begin) : nullptr, offsets ? offsets->length : 0);
}

RADICAL_ICALL("UnityEngine.Graphics::Internal_BlitMultiTap4(UnityEngine.Texture,UnityEngine.RenderTexture,UnityEngine.Material,UnityEngine.Vector2[])",
              void, graphics_blit_multi_tap4_direct,
              (Il2CppObject* source, Il2CppObject* dest, Il2CppObject* mat, Il2CppArray* offsets)) {
    ManagedSpanWrapper span =
        offsets ? ManagedSpanWrapper{managed::array_data(offsets), int32_t(il2cpp::il2cpp_array_length(offsets))}
                : ManagedSpanWrapper{nullptr, 0};
    graphics_blit_multi_tap4(managed::cached_ptr(source), managed::cached_ptr(dest), managed::cached_ptr(mat), &span);
}

RADICAL_ICALL("UnityEngine.Graphics::Internal_BlitMultiTap5_Injected(System.IntPtr,System.IntPtr,System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32)",
              void, graphics_blit_multi_tap5,
              (intptr_t source, intptr_t dest, intptr_t mat, ManagedSpanWrapper* offsets, int32_t dest_depth_slice)) {
    (void)dest_depth_slice;
    blit_multi_tap(object_cast<Texture>(source), object_cast<RenderTexture>(dest), object_cast<Material>(mat),
                   offsets ? static_cast<const Vector2*>(offsets->begin) : nullptr, offsets ? offsets->length : 0);
}

// --- the built-in render pipeline: no scriptable pipeline asset, no reflection system work ---

RADICAL_ICALL("UnityEngine.Rendering.GraphicsSettings::get_INTERNAL_currentRenderPipeline_Injected()", intptr_t,
              graphics_settings_current_pipeline, ()) {
    return 0;
}

RADICAL_ICALL("UnityEngine.Rendering.GraphicsSettings::Internal_GetSettingsForRenderPipeline_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
              intptr_t, graphics_settings_for_pipeline, (ManagedSpanWrapper* name)) {
    return 0;
}

RADICAL_ICALL("UnityEngine.Rendering.GraphicsSettings::get_lightsUseLinearIntensity()", bool, graphics_settings_linear_lights, ()) {
    return false;
}

RADICAL_ICALL("UnityEngine.Rendering.GraphicsSettings::get_transparencySortMode()", int32_t,
              graphics_settings_get_transparency_sort_mode, ()) {
    return assets::settings().transparency_sort_mode;
}

RADICAL_ICALL("UnityEngine.Rendering.GraphicsSettings::set_transparencySortMode(UnityEngine.TransparencySortMode)", void,
              graphics_settings_set_transparency_sort_mode, (int32_t mode)) {
    assets::set_transparency_sort_mode(mode);
}

RADICAL_ICALL("UnityEngine.Rendering.GraphicsSettings::get_transparencySortAxis_Injected(UnityEngine.Vector3&)", void,
              graphics_settings_get_transparency_sort_axis, (Vector3* ret)) {
    if (ret) *ret = assets::settings().transparency_sort_axis;
}

RADICAL_ICALL("UnityEngine.Rendering.GraphicsSettings::set_transparencySortAxis_Injected(UnityEngine.Vector3&)", void,
              graphics_settings_set_transparency_sort_axis, (const Vector3* axis)) {
    if (axis) assets::set_transparency_sort_axis(*axis);
}

RADICAL_ICALL("UnityEngine.Experimental.Rendering.BuiltinRuntimeReflectionSystem::BuiltinUpdate()", bool,
              reflection_builtin_update, ()) {
    return false;
}

RADICAL_ICALL("UnityEngine.Experimental.Rendering.ScriptableRuntimeReflectionSystemSettings::ScriptingDirtyReflectionSystemInstance()",
              void, reflection_dirty_instance, ()) {}

namespace {
int32_t g_default_render_pipeline_id = 0;
}

RADICAL_ICALL("UnityEngine.Rendering.GraphicsSettings::get_INTERNAL_defaultRenderPipeline()", Il2CppObject*,
              graphics_settings_get_default_pipeline, ()) {
    Object* o = g_default_render_pipeline_id ? find_object(g_default_render_pipeline_id) : nullptr;
    return managed::wrapper_of(o);
}

RADICAL_ICALL("UnityEngine.Rendering.GraphicsSettings::set_INTERNAL_defaultRenderPipeline(UnityEngine.ScriptableObject)",
              void, graphics_settings_set_default_pipeline, (Il2CppObject* value)) {
    Object* o = object_from_ptr(managed::cached_ptr(value));
    g_default_render_pipeline_id = o ? o->instance_id : 0;
}

// --- ComputeBuffer & ComputeShader (CPU-backed storage; supportsComputeShaders == false) -----

namespace {

struct ComputeBufferData {
    int32_t count = 0;
    int32_t stride = 0;
    int32_t type = 0;
    int32_t mode = 0;
    std::string name;
    std::vector<uint8_t> data;
};

NativeHandleTable<ComputeBufferData>& compute_buffer_table() {
    return NativeHandleTable<ComputeBufferData>::global();
}

intptr_t compute_buffer_m_ptr(Il2CppObject* self) {
    intptr_t ptr = 0;
    if (self) managed::instance_field(self, "m_Ptr", &ptr);
    return ptr;
}

ComputeBufferData* lookup_compute_buffer(Il2CppObject* self) {
    return compute_buffer_table().lookup(compute_buffer_m_ptr(self));
}

void copy_to_compute_buffer(ComputeBufferData* cb, Il2CppArray* data, int32_t managed_start, int32_t compute_start,
                            int32_t count, int32_t elem_size) {
    if (!cb || !data || managed_start < 0 || compute_start < 0 || count <= 0 || elem_size <= 0) return;
    const uint32_t arr_len = il2cpp::il2cpp_array_length(data);
    if (uint64_t(managed_start) + uint64_t(count) > uint64_t(arr_len)) return;
    const uint64_t byte_count = uint64_t(count) * uint64_t(elem_size);
    const uint64_t dst_off = uint64_t(compute_start) * uint64_t(elem_size);
    if (dst_off > cb->data.size() || byte_count > cb->data.size() - dst_off) return;
    const auto* src = static_cast<const uint8_t*>(managed::array_data(data));
    if (!src) return;
    std::memcpy(cb->data.data() + dst_off, src + uint64_t(managed_start) * uint64_t(elem_size), size_t(byte_count));
}

}  // namespace

RADICAL_ICALL("UnityEngine.ComputeBuffer::InitBuffer(System.Int32,System.Int32,UnityEngine.ComputeBufferType,UnityEngine.ComputeBufferMode)",
              intptr_t, compute_buffer_init, (int32_t count, int32_t stride, int32_t type, int32_t mode)) {
    const int32_t safe_count = std::max<int32_t>(0, count);
    const int32_t safe_stride = std::max<int32_t>(0, stride);
    constexpr uint64_t kMaxBytes = 64ull * 1024ull * 1024ull;
    const uint64_t total = uint64_t(safe_count) * uint64_t(safe_stride);
    ComputeBufferData init{};
    init.count = safe_count;
    init.stride = safe_stride;
    init.type = type;
    init.mode = mode;
    if (total > 0 && total <= kMaxBytes) init.data.resize(size_t(total), 0);
    return compute_buffer_table().create(std::move(init));
}

RADICAL_ICALL("UnityEngine.ComputeBuffer::DestroyBuffer(UnityEngine.ComputeBuffer)", void, compute_buffer_destroy,
              (Il2CppObject* buf)) {
    compute_buffer_table().destroy(compute_buffer_m_ptr(buf));
}

RADICAL_ICALL("UnityEngine.ComputeBuffer::get_count()", int32_t, compute_buffer_get_count, (Il2CppObject* self)) {
    auto* cb = lookup_compute_buffer(self);
    return cb ? cb->count : 0;
}

RADICAL_ICALL("UnityEngine.ComputeBuffer::get_stride()", int32_t, compute_buffer_get_stride, (Il2CppObject* self)) {
    auto* cb = lookup_compute_buffer(self);
    return cb ? cb->stride : 0;
}

RADICAL_ICALL("UnityEngine.ComputeBuffer::SetName(System.String)", void, compute_buffer_set_name,
              (Il2CppObject* self, Il2CppString* name)) {
    if (auto* cb = lookup_compute_buffer(self)) cb->name = managed::to_utf8(name);
}

RADICAL_ICALL("UnityEngine.ComputeBuffer::InternalSetData(System.Array,System.Int32,System.Int32,System.Int32,System.Int32)",
              void, compute_buffer_set_data,
              (Il2CppObject* self, Il2CppArray* data, int32_t managed_start, int32_t compute_start, int32_t count,
               int32_t elem_size)) {
    copy_to_compute_buffer(lookup_compute_buffer(self), data, managed_start, compute_start, count, elem_size);
}

RADICAL_ICALL("UnityEngine.ComputeBuffer::InternalGetData(System.Array,System.Int32,System.Int32,System.Int32,System.Int32)",
              void, compute_buffer_get_data,
              (Il2CppObject* self, Il2CppArray* data, int32_t managed_start, int32_t compute_start, int32_t count,
               int32_t elem_size)) {
    auto* cb = lookup_compute_buffer(self);
    if (!cb || !data || managed_start < 0 || compute_start < 0 || count <= 0 || elem_size <= 0) return;
    const uint32_t arr_len = il2cpp::il2cpp_array_length(data);
    if (uint64_t(managed_start) + uint64_t(count) > uint64_t(arr_len)) return;
    const uint64_t byte_count = uint64_t(count) * uint64_t(elem_size);
    const uint64_t src_off = uint64_t(compute_start) * uint64_t(elem_size);
    if (src_off > cb->data.size() || byte_count > cb->data.size() - src_off) return;
    auto* dst = static_cast<uint8_t*>(managed::array_data(data));
    if (!dst) return;
    std::memcpy(dst + uint64_t(managed_start) * uint64_t(elem_size), cb->data.data() + src_off, size_t(byte_count));
}

RADICAL_ICALL("UnityEngine.ComputeBuffer::CopyCount(UnityEngine.ComputeBuffer,UnityEngine.ComputeBuffer,System.Int32)",
              void, compute_buffer_copy_count, (Il2CppObject* src, Il2CppObject* dst, int32_t dst_offset_bytes)) {
    (void)src;
    auto* d = lookup_compute_buffer(dst);
    if (!d || dst_offset_bytes < 0 || size_t(dst_offset_bytes) + 4 > d->data.size()) return;
    const uint32_t zero = 0;
    std::memcpy(d->data.data() + dst_offset_bytes, &zero, 4);
}

RADICAL_ICALL("UnityEngine.ComputeShader::FindKernel(System.String)", int32_t, compute_shader_find_kernel,
              (Il2CppObject* self, Il2CppString* name)) {
    (void)self;
    (void)name;
    return 0;
}

RADICAL_ICALL("UnityEngine.ComputeShader::Dispatch(System.Int32,System.Int32,System.Int32,System.Int32)", void,
              compute_shader_dispatch, (Il2CppObject* self, int32_t kernel, int32_t gx, int32_t gy, int32_t gz)) {
    (void)self;
    (void)kernel;
    (void)gx;
    (void)gy;
    (void)gz;
}

RADICAL_ICALL("UnityEngine.ComputeShader::EnableKeyword(System.String)", void, compute_shader_enable_keyword,
              (Il2CppObject* self, Il2CppString* kw)) {
    (void)self;
    (void)kw;
}

RADICAL_ICALL("UnityEngine.ComputeShader::DisableKeyword(System.String)", void, compute_shader_disable_keyword,
              (Il2CppObject* self, Il2CppString* kw)) {
    (void)self;
    (void)kw;
}

RADICAL_ICALL("UnityEngine.ComputeShader::Internal_SetBuffer(System.Int32,System.Int32,UnityEngine.ComputeBuffer)", void,
              compute_shader_set_buffer, (Il2CppObject* self, int32_t kernel, int32_t name_id, Il2CppObject* buf)) {
    (void)self;
    (void)kernel;
    (void)name_id;
    (void)buf;
}

RADICAL_ICALL("UnityEngine.ComputeShader::SetFloat(System.Int32,System.Single)", void, compute_shader_set_float,
              (Il2CppObject* self, int32_t name_id, float val)) {
    (void)self;
    (void)name_id;
    (void)val;
}

RADICAL_ICALL("UnityEngine.ComputeShader::SetInt(System.Int32,System.Int32)", void, compute_shader_set_int,
              (Il2CppObject* self, int32_t name_id, int32_t val)) {
    (void)self;
    (void)name_id;
    (void)val;
}

RADICAL_ICALL("UnityEngine.ComputeShader::SetTexture(System.Int32,System.Int32,UnityEngine.Texture,System.Int32)", void,
              compute_shader_set_texture,
              (Il2CppObject* self, int32_t kernel, int32_t name_id, Il2CppObject* tex, int32_t mip)) {
    (void)self;
    (void)kernel;
    (void)name_id;
    (void)tex;
    (void)mip;
}

RADICAL_ICALL("UnityEngine.ComputeShader::SetVector_Injected(System.Int32,UnityEngine.Vector4&)", void,
              compute_shader_set_vector, (Il2CppObject* self, int32_t name_id, const Vector4* val)) {
    (void)self;
    (void)name_id;
    (void)val;
}

// --- CommandBuffer, CommandBufferExtensions & GraphicsFence ----------------------------------

namespace {

struct RenderTargetIdentifier {
    int32_t type;
    int32_t name_id;
    int32_t instance_id;
    intptr_t buffer_pointer;
    int32_t mip_level;
    int32_t cube_face;
    int32_t depth_slice;
};

struct RectInt {
    int32_t x_min;
    int32_t y_min;
    int32_t width;
    int32_t height;
};

struct CommandBufferData {
    enum class CmdKind : uint8_t {
        SetGlobalFloat,
        SetGlobalVector,
        SetGlobalTexture,
        SetGlobalConstantBuffer,
        EnableKeyword,
        DisableKeyword,
        GetTempRT,
        ReleaseTempRT,
        SetRenderTarget,
        ClearRenderTarget,
        SetViewport,
        SetViewProjectionMatrices,
        BlitTexture,
        BlitIdentifier,
        DrawMesh,
        DrawRenderer,
        DrawProcedural,
        DrawOcclusionMesh,
        DispatchCompute,
        SetComputeParam,
        BeginSample,
        EndSample,
        CreateFence,
        WaitFence,
    };
    struct Cmd {
        CmdKind kind = CmdKind::BeginSample;
        int32_t id0 = 0;
        int32_t id1 = 0;
        int32_t id2 = 0;
        int32_t id3 = 0;
        float fval = 0.0f;
        Vector4 vval{0, 0, 0, 0};
        Matrix4 mat0 = Matrix4::identity();
        Matrix4 mat1 = Matrix4::identity();
        RenderTargetIdentifier rt0{};
        RenderTargetIdentifier rt1{};
        std::string text{};
        std::shared_ptr<PropertySheet> override_props{};
        int filter = 1;
        bool supported = true;
    };

    std::string name;
    int32_t execution_flags = 0;
    int32_t camera_refs = 0;
    bool managed_released = false;
    std::vector<Cmd> commands;
};

NativeHandleTable<CommandBufferData>& cmdbuf_table() {
    return NativeHandleTable<CommandBufferData>::global();
}

intptr_t cmdbuf_m_ptr(Il2CppObject* self) {
    intptr_t ptr = 0;
    if (self) managed::instance_field(self, "m_Ptr", &ptr);
    return ptr;
}

CommandBufferData* lookup_cmdbuf(intptr_t ptr) { return cmdbuf_table().lookup(ptr); }
CommandBufferData* lookup_cmdbuf(Il2CppObject* self) { return lookup_cmdbuf(cmdbuf_m_ptr(self)); }

void execute_command_buffer_immediate(intptr_t handle) {
    auto* buffer = lookup_cmdbuf(handle);
    if (!buffer || buffer->commands.empty()) return;
    using Kind = CommandBufferData::CmdKind;
    // UnityEngine.Rendering.BuiltinRenderTextureType enum values (Unity 2020 / Unity 6):
    constexpr int kPropertyName = -4;
    constexpr int kBufferPtr = -3;
    constexpr int kRenderTexture = -2;
    constexpr int kBindableTexture = -1;
    constexpr int kNone = 0;
    constexpr int kCurrentActive = 1;
    constexpr int kCameraTarget = 2;

    struct ExecGuard {
        RenderTexture* saved_rt = nullptr;
        Rect saved_vp{};
        Matrix4 saved_view = Matrix4::identity();
        Matrix4 saved_proj = Matrix4::identity();
        Matrix4 saved_world = Matrix4::identity();
        bool rt_or_vp_dirty = false;
        bool mat_dirty = false;
        std::unordered_map<int, RenderTexture*> temps;

        ExecGuard() {
            saved_rt = active_target();
            saved_vp = pixel_viewport();
            get_render_matrices(saved_view, saved_proj, saved_world);
        }

        RenderTexture* live_saved_rt() const {
            return (saved_rt && !saved_rt->is_destroyed()) ? saved_rt : nullptr;
        }

        void release_temp_rt(RenderTexture* rt) {
            if (!rt) return;
            if (active_target() == rt) {
                set_active_target(live_saved_rt());
                rt_or_vp_dirty = true;
            }
            flush_deferred_blit_for(rt);
            release_temporary(rt);
        }

        ~ExecGuard() {
            RenderTexture* restore_rt = live_saved_rt();
            for (const auto& [id, rt] : temps) {
                if (active_target() == rt) {
                    set_active_target(restore_rt);
                    rt_or_vp_dirty = true;
                    break;
                }
            }
            for (auto& [id, rt] : temps) {
                flush_deferred_blit_for(rt);
                release_temporary(rt);
            }
            if (rt_or_vp_dirty) {
                set_active_target(restore_rt);
                gl_viewport(saved_vp);
            }
            if (mat_dirty) {
                set_render_matrices(saved_view, saved_proj, saved_world);
            }
        }
    } guard;

    auto& gp = global_properties();
    auto& temps = guard.temps;

    auto resolve_rt = [&](const RenderTargetIdentifier& id, RenderTexture*& out_rt) -> bool {
        switch (id.type) {
            case kPropertyName: {
                auto it = temps.find(id.name_id);
                if (it == temps.end()) return false;
                out_rt = it->second;
                return true;
            }
            case kBufferPtr: {
                if (id.instance_id == 0) {
                    out_rt = nullptr;
                    return true;
                }
                auto* rt = fast_object_cast<RenderTexture>(find_object(id.instance_id));
                if (!rt || rt->is_destroyed() || !rt->buffer_token) return false;
                const uintptr_t tok = uintptr_t(id.buffer_pointer);
                if (tok != rt->buffer_token && tok != (rt->buffer_token | 1)) return false;
                out_rt = rt;
                return true;
            }
            case kRenderTexture:
            case kBindableTexture: {
                if (id.instance_id == 0) {
                    out_rt = nullptr;
                    return true;
                }
                auto* rt = fast_object_cast<RenderTexture>(find_object(id.instance_id));
                if (!rt || rt->is_destroyed()) return false;
                out_rt = rt;
                return true;
            }
            case kCurrentActive:
                out_rt = active_target();
                return true;
            case kCameraTarget:
            case kNone:
                out_rt = nullptr;
                return true;
            default:
                return false;
        }
    };

    auto resolve_tex = [&](const RenderTargetIdentifier& id) -> Texture* {
        switch (id.type) {
            case kPropertyName: {
                auto it = temps.find(id.name_id);
                if (it != temps.end()) return it->second;
                if (const PropValue* pv = gp.find(id.name_id)) {
                    Texture* t = pv->texture();
                    return (t && !t->is_destroyed()) ? t : nullptr;
                }
                return nullptr;
            }
            case kBufferPtr: {
                if (id.instance_id == 0) return nullptr;
                auto* rt = fast_object_cast<RenderTexture>(find_object(id.instance_id));
                if (!rt || rt->is_destroyed() || !rt->buffer_token) return nullptr;
                const uintptr_t tok = uintptr_t(id.buffer_pointer);
                if (tok != rt->buffer_token && tok != (rt->buffer_token | 1)) return nullptr;
                return rt;
            }
            case kRenderTexture:
            case kBindableTexture: {
                if (id.instance_id == 0) return nullptr;
                auto* t = fast_object_cast<Texture>(find_object(id.instance_id));
                return (t && !t->is_destroyed()) ? t : nullptr;
            }
            case kCurrentActive:
                return active_target();
            case kNone:
            case kCameraTarget:
            default:
                return nullptr;
        }
    };

    auto draw_mesh_passes = [](Mesh* mesh, Material* mat, int32_t submesh, int32_t pass, const Matrix4& matrix,
                               const PropertySheet* override_props) {
        if (!mesh || mesh->is_destroyed() || !mat || mat->is_destroyed()) return;
        int32_t first_pass = pass >= 0 ? pass : 0;
        int32_t last_pass = pass >= 0 ? (pass + 1) : 1;
        if (pass < 0 && mat->shader && mat->shader->data) {
            if (const SubShader* sub = mat->shader->data->active(); sub && !sub->passes.empty())
                last_pass = int32_t(sub->passes.size());
        }
        for (int32_t p = first_pass; p < last_pass; ++p) {
            if (set_pass(mat, p)) draw_mesh_now(mesh, submesh, matrix, override_props);
        }
    };

    for (const auto& c : buffer->commands) {
        switch (c.kind) {
            case Kind::SetGlobalFloat: gp.set_float(c.id0, c.fval); break;
            case Kind::SetGlobalVector: {
                const float v[4] = {c.vval.x, c.vval.y, c.vval.z, c.vval.w};
                gp.set_vector(c.id0, v);
                break;
            }
            case Kind::SetGlobalTexture:
                if (Texture* t = resolve_tex(c.rt0)) gp.set_texture(c.id0, t);
                break;
            case Kind::EnableKeyword: enable_global_keyword(c.text); break;
            case Kind::DisableKeyword: disable_global_keyword(c.text); break;
            case Kind::GetTempRT: {
                if (auto prev = temps.find(c.id0); prev != temps.end()) {
                    guard.release_temp_rt(prev->second);
                    temps.erase(prev);
                }
                int ref_w = 0, ref_h = 0;
                if (RenderTexture* cur = active_target();
                    cur && !cur->is_destroyed() && cur->width > 0 && cur->height > 0) {
                    ref_w = cur->width;
                    ref_h = cur->height;
                } else if (Camera* cam = current_camera()) {
                    camera_target_size(cam, ref_w, ref_h);
                } else {
                    ref_w = player::state.screen_width;
                    ref_h = player::state.screen_height;
                    if (gfx::Device* dev = device()) dev->backbuffer_size(ref_w, ref_h);
                }
                const int w = c.vval.x > 0 ? int(c.vval.x) : std::max(1, ref_w);
                const int h = c.vval.y > 0 ? int(c.vval.y) : std::max(1, ref_h);
                const int msaa = std::max(1, c.id3);
                if (auto* rt = get_temporary(w, h, c.id1, c.id2, msaa, 1, 0, 2, 1)) {
                    rt->filter = c.filter;
                    temps[c.id0] = rt;
                    gp.set_texture(c.id0, rt);
                }
                break;
            }
            case Kind::ReleaseTempRT: {
                auto it = temps.find(c.id0);
                if (it != temps.end()) {
                    guard.release_temp_rt(it->second);
                    temps.erase(it);
                }
                break;
            }
            case Kind::SetRenderTarget: {
                RenderTexture* dst = nullptr;
                if (resolve_rt(c.rt0, dst)) {
                    set_active_target(dst);
                    guard.rt_or_vp_dirty = true;
                }
                break;
            }
            case Kind::ClearRenderTarget:
                gl_clear((c.id0 & 1) != 0, (c.id0 & 2) != 0, {c.vval.x, c.vval.y, c.vval.z, c.vval.w}, c.fval);
                break;
            case Kind::SetViewport:
                gl_viewport({c.vval.x, c.vval.y, c.vval.z, c.vval.w});
                guard.rt_or_vp_dirty = true;
                break;
            case Kind::SetViewProjectionMatrices: {
                Matrix4 view, proj, world;
                get_render_matrices(view, proj, world);
                set_render_matrices(c.mat0, c.mat1, world);
                guard.mat_dirty = true;
                break;
            }
            case Kind::BlitTexture: {
                auto* src = c.id2 ? fast_object_cast<Texture>(find_object(c.id2)) : nullptr;
                auto* mat = c.id1 ? fast_object_cast<Material>(find_object(c.id1)) : nullptr;
                RenderTexture* dst = nullptr;
                if (src && !src->is_destroyed() && resolve_rt(c.rt0, dst)) {
                    blit(src, dst, mat, c.id0, {c.vval.x, c.vval.y}, {c.vval.z, c.vval.w});
                    guard.rt_or_vp_dirty = true;
                }
                break;
            }
            case Kind::BlitIdentifier: {
                Texture* src = resolve_tex(c.rt0);
                RenderTexture* dst = nullptr;
                auto* mat = c.id1 ? fast_object_cast<Material>(find_object(c.id1)) : nullptr;
                if (src && resolve_rt(c.rt1, dst)) {
                    blit(src, dst, mat, c.id0, {c.vval.x, c.vval.y}, {c.vval.z, c.vval.w});
                    guard.rt_or_vp_dirty = true;
                }
                break;
            }
            case Kind::DrawMesh: {
                auto* mesh = c.id2 ? fast_object_cast<Mesh>(find_object(c.id2)) : nullptr;
                auto* mat = c.id3 ? fast_object_cast<Material>(find_object(c.id3)) : nullptr;
                draw_mesh_passes(mesh, mat, c.id0, c.id1, c.mat0, c.override_props.get());
                break;
            }
            case Kind::DrawRenderer: {
                auto* r = c.id2 ? fast_object_cast<Renderer>(find_object(c.id2)) : nullptr;
                auto* mat = c.id3 ? fast_object_cast<Material>(find_object(c.id3)) : nullptr;
                if (!r || r->is_destroyed() || !mat || mat->is_destroyed()) break;
                Mesh* mesh = nullptr;
                if (r->class_id == ClassID::MeshRenderer) mesh = static_cast<MeshRenderer*>(r)->active_mesh();
                else if (r->class_id == ClassID::SkinnedMeshRenderer)
                    mesh = static_cast<SkinnedMeshRenderer*>(r)->active_mesh();
                if (!mesh || mesh->is_destroyed()) break;
                Transform* tr = r->render_transform();
                const Matrix4 world = tr ? transform_local_to_world(tr) : Matrix4::identity();
                draw_mesh_passes(mesh, mat, c.id0, c.id1, world, r->property_block_if_any());
                break;
            }
            default: break;
        }
    }
}

}  // namespace

namespace radical::render {

bool retain_command_buffer(intptr_t handle) {
    bool ok = false;
    cmdbuf_table().with_handle(handle, [&](CommandBufferData& cb) {
        if (!cb.managed_released) {
            ++cb.camera_refs;
            ok = true;
        }
    });
    return ok;
}

void release_command_buffer(intptr_t handle) {
    bool should_destroy = false;
    cmdbuf_table().with_handle(handle, [&](CommandBufferData& cb) {
        if (cb.camera_refs > 0) --cb.camera_refs;
        should_destroy = (cb.managed_released && cb.camera_refs == 0);
    });
    if (should_destroy) cmdbuf_table().destroy(handle);
}

}  // namespace radical::render

RADICAL_ICALL("UnityEngine.Graphics::ExecuteCommandBuffer_Injected(System.IntPtr)", void,
              graphics_execute_command_buffer, (intptr_t buffer)) {
    execute_command_buffer_immediate(buffer);
}

RADICAL_ICALL("UnityEngine.Graphics::ExecuteCommandBuffer(UnityEngine.Rendering.CommandBuffer)", void,
              graphics_execute_command_buffer_direct, (Il2CppObject* buffer)) {
    execute_command_buffer_immediate(cmdbuf_m_ptr(buffer));
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::InitBuffer()", intptr_t, cmdbuf_init, ()) {
    return cmdbuf_table().create();
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::ReleaseBuffer_Injected(System.IntPtr)", void, cmdbuf_release_u6,
              (intptr_t self)) {
    bool should_destroy = false;
    cmdbuf_table().with_handle(self, [&](CommandBufferData& cb) {
        if (!cb.managed_released) {
            cb.managed_released = true;
            should_destroy = (cb.camera_refs == 0);
        }
    });
    if (should_destroy) cmdbuf_table().destroy(self);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::ReleaseBuffer()", void, cmdbuf_release, (Il2CppObject* self)) {
    cmdbuf_release_u6(cmdbuf_m_ptr(self));
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::Clear_Injected(System.IntPtr)", void, cmdbuf_clear_u6,
              (intptr_t self)) {
    if (auto* cb = lookup_cmdbuf(self)) cb->commands.clear();
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::Clear()", void, cmdbuf_clear, (Il2CppObject* self)) {
    cmdbuf_clear_u6(cmdbuf_m_ptr(self));
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::get_name_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, cmdbuf_get_name_u6, (intptr_t self, ManagedSpanWrapper* ret)) {
    auto* cb = lookup_cmdbuf(self);
    managed::set_out_string(ret, cb ? std::string_view(cb->name) : std::string_view{});
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::set_name_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, cmdbuf_set_name_u6, (intptr_t self, ManagedSpanWrapper* name)) {
    if (auto* cb = lookup_cmdbuf(self)) cb->name = managed::to_utf8(name);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::get_name()", Il2CppString*, cmdbuf_get_name, (Il2CppObject* self)) {
    auto* cb = lookup_cmdbuf(self);
    if (!cb) return il2cpp::il2cpp_string_new("");
    return il2cpp::il2cpp_string_new_len(cb->name.data(), uint32_t(cb->name.size()));
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::set_name(System.String)", void, cmdbuf_set_name,
              (Il2CppObject* self, Il2CppString* name)) {
    if (auto* cb = lookup_cmdbuf(self)) cb->name = managed::to_utf8(name);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::SetExecutionFlags_Injected(System.IntPtr,UnityEngine.Rendering.CommandBufferExecutionFlags)",
              void, cmdbuf_set_execution_flags_u6, (intptr_t self, int32_t flags)) {
    if (auto* cb = lookup_cmdbuf(self)) cb->execution_flags = flags;
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::SetExecutionFlags(UnityEngine.Rendering.CommandBufferExecutionFlags)",
              void, cmdbuf_set_execution_flags, (Il2CppObject* self, int32_t flags)) {
    cmdbuf_set_execution_flags_u6(cmdbuf_m_ptr(self), flags);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::ValidateAgainstExecutionFlags_Injected(System.IntPtr,UnityEngine.Rendering.CommandBufferExecutionFlags,UnityEngine.Rendering.CommandBufferExecutionFlags)",
              bool, cmdbuf_validate_execution_flags_u6, (intptr_t self, int32_t required, int32_t invalid)) {
    auto* cb = lookup_cmdbuf(self);
    const int32_t flags = cb ? cb->execution_flags : 0;
    return ((flags & required) == required) && ((flags & invalid) == 0);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::ValidateAgainstExecutionFlags(UnityEngine.Rendering.CommandBufferExecutionFlags,UnityEngine.Rendering.CommandBufferExecutionFlags)",
              bool, cmdbuf_validate_execution_flags, (Il2CppObject* self, int32_t required, int32_t invalid)) {
    return cmdbuf_validate_execution_flags_u6(cmdbuf_m_ptr(self), required, invalid);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::BeginSample_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, cmdbuf_begin_sample_u6, (intptr_t self, ManagedSpanWrapper* name)) {
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::BeginSample;
        c.text = managed::to_utf8(name);
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::EndSample_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, cmdbuf_end_sample_u6, (intptr_t self, ManagedSpanWrapper* name)) {
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::EndSample;
        c.text = managed::to_utf8(name);
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::BeginSample_CustomSampler_Injected(System.IntPtr,System.IntPtr)",
              void, cmdbuf_begin_sample_custom_u6, (intptr_t self, intptr_t sampler)) {
    (void)sampler;
    if (auto* cb = lookup_cmdbuf(self)) cb->commands.push_back({CommandBufferData::CmdKind::BeginSample});
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::EndSample_CustomSampler_Injected(System.IntPtr,System.IntPtr)",
              void, cmdbuf_end_sample_custom_u6, (intptr_t self, intptr_t sampler)) {
    (void)sampler;
    if (auto* cb = lookup_cmdbuf(self)) cb->commands.push_back({CommandBufferData::CmdKind::EndSample});
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::BeginSample(System.String)", void, cmdbuf_begin_sample,
              (Il2CppObject* self, Il2CppString* name)) {
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::BeginSample;
        c.text = managed::to_utf8(name);
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::EndSample(System.String)", void, cmdbuf_end_sample,
              (Il2CppObject* self, Il2CppString* name)) {
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::EndSample;
        c.text = managed::to_utf8(name);
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::BeginSample_CustomSampler(UnityEngine.Profiling.CustomSampler)",
              void, cmdbuf_begin_sample_custom, (Il2CppObject* self, Il2CppObject* sampler)) {
    (void)sampler;
    if (auto* cb = lookup_cmdbuf(self)) cb->commands.push_back({CommandBufferData::CmdKind::BeginSample});
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::EndSample_CustomSampler(UnityEngine.Profiling.CustomSampler)",
              void, cmdbuf_end_sample_custom, (Il2CppObject* self, Il2CppObject* sampler)) {
    (void)sampler;
    if (auto* cb = lookup_cmdbuf(self)) cb->commands.push_back({CommandBufferData::CmdKind::EndSample});
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::EnableShaderKeyword_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, cmdbuf_enable_keyword_u6, (intptr_t self, ManagedSpanWrapper* kw)) {
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::EnableKeyword;
        c.text = managed::to_utf8(kw);
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::DisableShaderKeyword_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, cmdbuf_disable_keyword_u6, (intptr_t self, ManagedSpanWrapper* kw)) {
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::DisableKeyword;
        c.text = managed::to_utf8(kw);
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::EnableShaderKeyword(System.String)", void, cmdbuf_enable_keyword,
              (Il2CppObject* self, Il2CppString* kw)) {
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::EnableKeyword;
        c.text = managed::to_utf8(kw);
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::DisableShaderKeyword(System.String)", void, cmdbuf_disable_keyword,
              (Il2CppObject* self, Il2CppString* kw)) {
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::DisableKeyword;
        c.text = managed::to_utf8(kw);
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::SetGlobalFloat_Injected(System.IntPtr,System.Int32,System.Single)",
              void, cmdbuf_set_global_float_u6, (intptr_t self, int32_t name_id, float value)) {
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::SetGlobalFloat;
        c.id0 = name_id;
        c.fval = value;
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::SetGlobalFloat(System.Int32,System.Single)", void,
              cmdbuf_set_global_float, (Il2CppObject* self, int32_t name_id, float value)) {
    cmdbuf_set_global_float_u6(cmdbuf_m_ptr(self), name_id, value);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::SetGlobalVector_Injected(System.IntPtr,System.Int32,UnityEngine.Vector4&)",
              void, cmdbuf_set_global_vector_u6, (intptr_t self, int32_t name_id, const Vector4* value)) {
    if (auto* cb = lookup_cmdbuf(self); cb && value) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::SetGlobalVector;
        c.id0 = name_id;
        c.vval = *value;
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::SetGlobalVector_Injected(System.Int32,UnityEngine.Vector4&)", void,
              cmdbuf_set_global_vector, (Il2CppObject* self, int32_t name_id, const Vector4* value)) {
    cmdbuf_set_global_vector_u6(cmdbuf_m_ptr(self), name_id, value);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::SetGlobalTexture_Impl_Injected(System.IntPtr,System.Int32,UnityEngine.Rendering.RenderTargetIdentifier&,UnityEngine.Rendering.RenderTextureSubElement)",
              void, cmdbuf_set_global_texture_u6,
              (intptr_t self, int32_t name_id, const RenderTargetIdentifier* rt, int32_t element)) {
    if (auto* cb = lookup_cmdbuf(self); cb && rt) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::SetGlobalTexture;
        c.id0 = name_id;
        c.id1 = element;
        c.rt0 = *rt;
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::SetGlobalTexture_Impl(System.Int32,UnityEngine.Rendering.RenderTargetIdentifier&,UnityEngine.Rendering.RenderTextureSubElement)",
              void, cmdbuf_set_global_texture,
              (Il2CppObject* self, int32_t name_id, const RenderTargetIdentifier* rt, int32_t element)) {
    cmdbuf_set_global_texture_u6(cmdbuf_m_ptr(self), name_id, rt, element);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::SetGlobalConstantBufferInternal_Injected(System.IntPtr,System.IntPtr,System.Int32,System.Int32,System.Int32)",
              void, cmdbuf_set_global_cbuf_u6,
              (intptr_t self, intptr_t buffer, int32_t name_id, int32_t offset, int32_t size)) {
    (void)buffer;
    (void)offset;
    (void)size;
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::SetGlobalConstantBuffer;
        c.id0 = name_id;
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::SetGlobalConstantBufferInternal(UnityEngine.ComputeBuffer,System.Int32,System.Int32,System.Int32)",
              void, cmdbuf_set_global_cbuf,
              (Il2CppObject* self, Il2CppObject* buffer, int32_t name_id, int32_t offset, int32_t size)) {
    cmdbuf_set_global_cbuf_u6(cmdbuf_m_ptr(self), compute_buffer_m_ptr(buffer), name_id, offset, size);
}

RADICAL_ICALL(
    "UnityEngine.Rendering.CommandBuffer::GetTemporaryRT_Injected(System.IntPtr,System.Int32,System.Int32,System.Int32,UnityEngine.FilterMode,UnityEngine.Experimental.Rendering.GraphicsFormat,UnityEngine.Experimental.Rendering.GraphicsFormat,System.Int32,System.Boolean,UnityEngine.RenderTextureMemoryless,System.Boolean,UnityEngine.Rendering.ShadowSamplingMode)",
    void, cmdbuf_get_temp_rt_u6,
    (intptr_t self, int32_t name_id, int32_t width, int32_t height, int32_t filter, int32_t format,
     int32_t depth_stencil_format, int32_t aa, bool enable_random_write, int32_t memoryless, bool use_dynamic_scale,
     int32_t shadow_sampling_mode)) {
    (void)shadow_sampling_mode;
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::GetTempRT;
        c.id1 = format;
        c.id2 = depth_stencil_format;
        c.id3 = std::max(1, aa);
        c.filter = filter;
        c.supported = depth_stencil_format == 0 && aa == 1 && !enable_random_write && !memoryless &&
                      !use_dynamic_scale && (width == -1 || width > 0) && (height == -1 || height > 0);
        c.id0 = name_id;
        c.vval = {float(width), float(height), 0.0f, 0.0f};
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::GetTemporaryRT(System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.FilterMode,UnityEngine.Experimental.Rendering.GraphicsFormat,System.Int32,System.Boolean,UnityEngine.RenderTextureMemoryless,System.Boolean)",
              void, cmdbuf_get_temp_rt,
              (Il2CppObject* self, int32_t name_id, int32_t width, int32_t height, int32_t depth_buffer, int32_t filter,
               int32_t format, int32_t aa, bool enable_random_write, int32_t memoryless, bool use_dynamic_scale)) {
    const int32_t depth_fmt = depth_buffer > 0 ? fmt::depth_from_bits(std::min(depth_buffer, 24)) : 0;
    cmdbuf_get_temp_rt_u6(cmdbuf_m_ptr(self), name_id, width, height, filter, format, depth_fmt, aa,
                          enable_random_write, memoryless, use_dynamic_scale, 2);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::ReleaseTemporaryRT_Injected(System.IntPtr,System.Int32)", void,
              cmdbuf_release_temp_rt_u6, (intptr_t self, int32_t name_id)) {
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::ReleaseTempRT;
        c.id0 = name_id;
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::ReleaseTemporaryRT(System.Int32)", void, cmdbuf_release_temp_rt,
              (Il2CppObject* self, int32_t name_id)) {
    cmdbuf_release_temp_rt_u6(cmdbuf_m_ptr(self), name_id);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::Blit_Texture_Injected(System.IntPtr,System.IntPtr,UnityEngine.Rendering.RenderTargetIdentifier&,System.IntPtr,System.Int32,UnityEngine.Vector2&,UnityEngine.Vector2&,System.Int32,System.Int32)",
              void, cmdbuf_blit_texture_u6,
              (intptr_t self, intptr_t source, const RenderTargetIdentifier* dest, intptr_t mat, int32_t pass,
               const Vector2* scale, const Vector2* offset, int32_t src_depth_slice, int32_t dst_depth_slice)) {
    (void)src_depth_slice;
    (void)dst_depth_slice;
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::BlitTexture;
        c.id0 = pass;
        if (auto* m = object_cast<Material>(mat)) c.id1 = m->instance_id;
        if (auto* s = object_cast<Texture>(source)) c.id2 = s->instance_id;
        if (dest) c.rt0 = *dest;
        c.vval = {scale ? scale->x : 1.0f, scale ? scale->y : 1.0f, offset ? offset->x : 0.0f,
                  offset ? offset->y : 0.0f};
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::Blit_Texture_Injected(UnityEngine.Texture,UnityEngine.Rendering.RenderTargetIdentifier&,UnityEngine.Material,System.Int32,UnityEngine.Vector2&,UnityEngine.Vector2&,System.Int32,System.Int32)",
              void, cmdbuf_blit_texture,
              (Il2CppObject* self, Il2CppObject* source, const RenderTargetIdentifier* dest, Il2CppObject* mat,
               int32_t pass, const Vector2* scale, const Vector2* offset, int32_t src_depth_slice,
               int32_t dst_depth_slice)) {
    cmdbuf_blit_texture_u6(cmdbuf_m_ptr(self), managed::cached_ptr(source), dest, managed::cached_ptr(mat), pass, scale,
                           offset, src_depth_slice, dst_depth_slice);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::Blit_Identifier_Injected(System.IntPtr,UnityEngine.Rendering.RenderTargetIdentifier&,UnityEngine.Rendering.RenderTargetIdentifier&,System.IntPtr,System.Int32,UnityEngine.Vector2&,UnityEngine.Vector2&,System.Int32,System.Int32)",
              void, cmdbuf_blit_identifier_u6,
              (intptr_t self, const RenderTargetIdentifier* source, const RenderTargetIdentifier* dest, intptr_t mat,
               int32_t pass, const Vector2* scale, const Vector2* offset, int32_t src_depth_slice,
               int32_t dst_depth_slice)) {
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::BlitIdentifier;
        if (auto* m = object_cast<Material>(mat)) c.id1 = m->instance_id;
        c.supported = source && dest && (!mat || c.id1) && src_depth_slice <= 0 && dst_depth_slice <= 0 &&
                      (!scale || (scale->x == 1 && scale->y == 1)) && (!offset || (!offset->x && !offset->y));
        c.id0 = pass;
        if (source) c.rt0 = *source;
        if (dest) c.rt1 = *dest;
        c.vval = {scale ? scale->x : 1.0f, scale ? scale->y : 1.0f, offset ? offset->x : 0.0f,
                  offset ? offset->y : 0.0f};
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::Blit_Identifier_Injected(UnityEngine.Rendering.RenderTargetIdentifier&,UnityEngine.Rendering.RenderTargetIdentifier&,UnityEngine.Material,System.Int32,UnityEngine.Vector2&,UnityEngine.Vector2&,System.Int32,System.Int32)",
              void, cmdbuf_blit_identifier,
              (Il2CppObject* self, const RenderTargetIdentifier* source, const RenderTargetIdentifier* dest,
               Il2CppObject* mat, int32_t pass, const Vector2* scale, const Vector2* offset, int32_t src_depth_slice,
               int32_t dst_depth_slice)) {
    cmdbuf_blit_identifier_u6(cmdbuf_m_ptr(self), source, dest, managed::cached_ptr(mat), pass, scale, offset,
                              src_depth_slice, dst_depth_slice);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::ClearRenderTargetSingle_Internal_Injected(System.IntPtr,UnityEngine.Rendering.RTClearFlags,UnityEngine.Color&,System.Single,System.UInt32)",
              void, cmdbuf_clear_rt_single_u6,
              (intptr_t self, int32_t clear_flags, const Color* bg, float depth, uint32_t stencil)) {
    (void)stencil;
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::ClearRenderTarget;
        // RTClearFlags: Color = 1, Depth = 2, Stencil = 4.
        const bool clear_color = (clear_flags & 1) != 0;
        const bool clear_depth = (clear_flags & 2) != 0;
        c.id0 = (clear_depth ? 1 : 0) | (clear_color ? 2 : 0);
        c.fval = depth;
        if (bg) c.vval = {bg->r, bg->g, bg->b, bg->a};
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::ClearRenderTarget_Injected(System.Boolean,System.Boolean,UnityEngine.Color&,System.Single)",
              void, cmdbuf_clear_rt,
              (Il2CppObject* self, bool clear_depth, bool clear_color, const Color* bg, float depth)) {
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::ClearRenderTarget;
        c.id0 = (clear_depth ? 1 : 0) | (clear_color ? 2 : 0);
        c.fval = depth;
        if (bg) c.vval = {bg->r, bg->g, bg->b, bg->a};
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::SetRenderTargetSingle_Internal_Injected(System.IntPtr,UnityEngine.Rendering.RenderTargetIdentifier&,UnityEngine.Rendering.RenderBufferLoadAction,UnityEngine.Rendering.RenderBufferStoreAction,UnityEngine.Rendering.RenderBufferLoadAction,UnityEngine.Rendering.RenderBufferStoreAction)",
              void, cmdbuf_set_rt_single_u6,
              (intptr_t self, const RenderTargetIdentifier* rt, int32_t color_load, int32_t color_store,
               int32_t depth_load, int32_t depth_store)) {
    (void)color_load;
    (void)color_store;
    (void)depth_load;
    (void)depth_store;
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::SetRenderTarget;
        if (rt) c.rt0 = *rt;
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::SetRenderTargetSingle_Internal_Injected(UnityEngine.Rendering.RenderTargetIdentifier&,UnityEngine.Rendering.RenderBufferLoadAction,UnityEngine.Rendering.RenderBufferStoreAction,UnityEngine.Rendering.RenderBufferLoadAction,UnityEngine.Rendering.RenderBufferStoreAction)",
              void, cmdbuf_set_rt_single,
              (Il2CppObject* self, const RenderTargetIdentifier* rt, int32_t color_load, int32_t color_store,
               int32_t depth_load, int32_t depth_store)) {
    cmdbuf_set_rt_single_u6(cmdbuf_m_ptr(self), rt, color_load, color_store, depth_load, depth_store);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::SetRenderTargetColorDepth_Internal_Injected(System.IntPtr,UnityEngine.Rendering.RenderTargetIdentifier&,UnityEngine.Rendering.RenderTargetIdentifier&,UnityEngine.Rendering.RenderBufferLoadAction,UnityEngine.Rendering.RenderBufferStoreAction,UnityEngine.Rendering.RenderBufferLoadAction,UnityEngine.Rendering.RenderBufferStoreAction,UnityEngine.Rendering.RenderTargetFlags)",
              void, cmdbuf_set_rt_color_depth_u6,
              (intptr_t self, const RenderTargetIdentifier* color, const RenderTargetIdentifier* depth,
               int32_t color_load, int32_t color_store, int32_t depth_load, int32_t depth_store, int32_t flags)) {
    (void)color_load;
    (void)color_store;
    (void)depth_load;
    (void)depth_store;
    (void)flags;
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::SetRenderTarget;
        if (color) c.rt0 = *color;
        if (depth) c.rt1 = *depth;
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::SetRenderTargetColorDepth_Internal_Injected(UnityEngine.Rendering.RenderTargetIdentifier&,UnityEngine.Rendering.RenderTargetIdentifier&,UnityEngine.Rendering.RenderBufferLoadAction,UnityEngine.Rendering.RenderBufferStoreAction,UnityEngine.Rendering.RenderBufferLoadAction,UnityEngine.Rendering.RenderBufferStoreAction,UnityEngine.Rendering.RenderTargetFlags)",
              void, cmdbuf_set_rt_color_depth,
              (Il2CppObject* self, const RenderTargetIdentifier* color, const RenderTargetIdentifier* depth,
               int32_t color_load, int32_t color_store, int32_t depth_load, int32_t depth_store, int32_t flags)) {
    cmdbuf_set_rt_color_depth_u6(cmdbuf_m_ptr(self), color, depth, color_load, color_store, depth_load, depth_store,
                                 flags);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::SetRenderTargetMulti_Internal_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Rendering.RenderTargetIdentifier&,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Rendering.RenderBufferLoadAction,UnityEngine.Rendering.RenderBufferStoreAction,UnityEngine.Rendering.RenderTargetFlags)",
              void, cmdbuf_set_rt_multi_u6,
              (intptr_t self, ManagedSpanWrapper* colors, const RenderTargetIdentifier* depth,
               ManagedSpanWrapper* color_loads, ManagedSpanWrapper* color_stores, int32_t depth_load,
               int32_t depth_store, int32_t flags)) {
    (void)color_loads;
    (void)color_stores;
    (void)depth_load;
    (void)depth_store;
    (void)flags;
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::SetRenderTarget;
        if (colors && colors->begin && colors->length > 0)
            c.rt0 = static_cast<const RenderTargetIdentifier*>(colors->begin)[0];
        if (depth) c.rt1 = *depth;
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::SetRenderTargetMulti_Internal_Injected(UnityEngine.Rendering.RenderTargetIdentifier[],UnityEngine.Rendering.RenderTargetIdentifier&,UnityEngine.Rendering.RenderBufferLoadAction[],UnityEngine.Rendering.RenderBufferStoreAction[],UnityEngine.Rendering.RenderBufferLoadAction,UnityEngine.Rendering.RenderBufferStoreAction,UnityEngine.Rendering.RenderTargetFlags)",
              void, cmdbuf_set_rt_multi,
              (Il2CppObject* self, Il2CppArray* colors, const RenderTargetIdentifier* depth, Il2CppArray* color_loads,
               Il2CppArray* color_stores, int32_t depth_load, int32_t depth_store, int32_t flags)) {
    (void)colors;
    (void)color_loads;
    (void)color_stores;
    (void)depth_load;
    (void)depth_store;
    (void)flags;
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::SetRenderTarget;
        if (depth) c.rt1 = *depth;
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::SetRenderTargetMultiSubtarget_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Rendering.RenderTargetIdentifier&,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Rendering.RenderBufferLoadAction,UnityEngine.Rendering.RenderBufferStoreAction,System.Int32,UnityEngine.CubemapFace,System.Int32)",
              void, cmdbuf_set_rt_multi_subtarget_u6,
              (intptr_t self, ManagedSpanWrapper* colors, const RenderTargetIdentifier* depth,
               ManagedSpanWrapper* color_loads, ManagedSpanWrapper* color_stores, int32_t depth_load,
               int32_t depth_store, int32_t mip, int32_t face, int32_t slice)) {
    (void)color_loads;
    (void)color_stores;
    (void)depth_load;
    (void)depth_store;
    (void)mip;
    (void)face;
    (void)slice;
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::SetRenderTarget;
        if (colors && colors->begin && colors->length > 0)
            c.rt0 = static_cast<const RenderTargetIdentifier*>(colors->begin)[0];
        if (depth) c.rt1 = *depth;
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::SetRenderTargetMultiSubtarget_Injected(UnityEngine.Rendering.RenderTargetIdentifier[],UnityEngine.Rendering.RenderTargetIdentifier&,UnityEngine.Rendering.RenderBufferLoadAction[],UnityEngine.Rendering.RenderBufferStoreAction[],UnityEngine.Rendering.RenderBufferLoadAction,UnityEngine.Rendering.RenderBufferStoreAction,System.Int32,UnityEngine.CubemapFace,System.Int32)",
              void, cmdbuf_set_rt_multi_subtarget,
              (Il2CppObject* self, Il2CppArray* colors, const RenderTargetIdentifier* depth, Il2CppArray* color_loads,
               Il2CppArray* color_stores, int32_t depth_load, int32_t depth_store, int32_t mip, int32_t face,
               int32_t slice)) {
    (void)colors;
    (void)color_loads;
    (void)color_stores;
    (void)depth_load;
    (void)depth_store;
    (void)mip;
    (void)face;
    (void)slice;
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::SetRenderTarget;
        if (depth) c.rt1 = *depth;
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::SetViewport_Injected(System.IntPtr,UnityEngine.Rect&)", void,
              cmdbuf_set_viewport_u6, (intptr_t self, const Rect* pixel_rect)) {
    if (auto* cb = lookup_cmdbuf(self); cb && pixel_rect) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::SetViewport;
        c.vval = {pixel_rect->x, pixel_rect->y, pixel_rect->width, pixel_rect->height};
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::SetViewport_Injected(UnityEngine.Rect&)", void, cmdbuf_set_viewport,
              (Il2CppObject* self, const Rect* pixel_rect)) {
    cmdbuf_set_viewport_u6(cmdbuf_m_ptr(self), pixel_rect);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::SetViewProjectionMatrices_Injected(System.IntPtr,UnityEngine.Matrix4x4&,UnityEngine.Matrix4x4&)",
              void, cmdbuf_set_view_proj_u6, (intptr_t self, const Matrix4* view, const Matrix4* proj)) {
    if (auto* cb = lookup_cmdbuf(self); cb && view && proj) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::SetViewProjectionMatrices;
        c.mat0 = *view;
        c.mat1 = *proj;
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::Internal_DrawMesh_Injected(System.IntPtr,System.IntPtr,UnityEngine.Matrix4x4&,System.IntPtr,System.Int32,System.Int32,System.IntPtr)",
              void, cmdbuf_draw_mesh_u6,
              (intptr_t self, intptr_t mesh, const Matrix4* matrix, intptr_t mat, int32_t submesh, int32_t pass,
               intptr_t props)) {
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::DrawMesh;
        c.id0 = submesh;
        c.id1 = pass;
        if (auto* m = object_cast<Mesh>(mesh)) c.id2 = m->instance_id;
        if (auto* mt = object_cast<Material>(mat)) c.id3 = mt->instance_id;
        if (matrix) c.mat0 = *matrix;
        if (MaterialPropertyBlock* mpb = property_block(props); mpb && !mpb->props.empty())
            c.override_props = std::make_shared<PropertySheet>(mpb->props);
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::Internal_DrawMesh_Injected(UnityEngine.Mesh,UnityEngine.Matrix4x4&,UnityEngine.Material,System.Int32,System.Int32,UnityEngine.MaterialPropertyBlock)",
              void, cmdbuf_draw_mesh,
              (Il2CppObject* self, Il2CppObject* mesh, const Matrix4* matrix, Il2CppObject* mat, int32_t submesh,
               int32_t pass, Il2CppObject* props)) {
    cmdbuf_draw_mesh_u6(cmdbuf_m_ptr(self), managed::cached_ptr(mesh), matrix, managed::cached_ptr(mat), submesh, pass,
                        property_block_m_ptr(props));
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::Internal_DrawRenderer_Injected(System.IntPtr,System.IntPtr,System.IntPtr,System.Int32,System.Int32)",
              void, cmdbuf_draw_renderer_u6,
              (intptr_t self, intptr_t renderer, intptr_t mat, int32_t submesh, int32_t pass)) {
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::DrawRenderer;
        c.id0 = submesh;
        c.id1 = pass;
        if (auto* r = object_cast<Renderer>(renderer)) c.id2 = r->instance_id;
        if (auto* mt = object_cast<Material>(mat)) c.id3 = mt->instance_id;
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::Internal_DrawRenderer(UnityEngine.Renderer,UnityEngine.Material,System.Int32,System.Int32)",
              void, cmdbuf_draw_renderer,
              (Il2CppObject* self, Il2CppObject* renderer, Il2CppObject* mat, int32_t submesh, int32_t pass)) {
    cmdbuf_draw_renderer_u6(cmdbuf_m_ptr(self), managed::cached_ptr(renderer), managed::cached_ptr(mat), submesh, pass);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::Internal_DrawProcedural_Injected(System.IntPtr,UnityEngine.Matrix4x4&,System.IntPtr,System.Int32,UnityEngine.MeshTopology,System.Int32,System.Int32,System.IntPtr)",
              void, cmdbuf_draw_procedural_u6,
              (intptr_t self, const Matrix4* matrix, intptr_t mat, int32_t pass, int32_t topo, int32_t vert_count,
               int32_t inst_count, intptr_t props)) {
    (void)matrix;
    (void)mat;
    (void)topo;
    (void)inst_count;
    (void)props;
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::DrawProcedural;
        c.id0 = pass;
        c.id1 = vert_count;
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::Internal_DrawProcedural_Injected(UnityEngine.Matrix4x4&,UnityEngine.Material,System.Int32,UnityEngine.MeshTopology,System.Int32,System.Int32,UnityEngine.MaterialPropertyBlock)",
              void, cmdbuf_draw_procedural,
              (Il2CppObject* self, const Matrix4* matrix, Il2CppObject* mat, int32_t pass, int32_t topo,
               int32_t vert_count, int32_t inst_count, Il2CppObject* props)) {
    cmdbuf_draw_procedural_u6(cmdbuf_m_ptr(self), matrix, managed::cached_ptr(mat), pass, topo, vert_count, inst_count,
                              property_block_m_ptr(props));
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::Internal_DrawOcclusionMesh_Injected(System.IntPtr,UnityEngine.RectInt&)",
              void, cmdbuf_draw_occlusion_mesh_u6, (intptr_t self, const RectInt* rect)) {
    (void)rect;
    if (auto* cb = lookup_cmdbuf(self)) cb->commands.push_back({CommandBufferData::CmdKind::DrawOcclusionMesh});
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::Internal_DrawOcclusionMesh_Injected(UnityEngine.RectInt&)", void,
              cmdbuf_draw_occlusion_mesh, (Il2CppObject* self, const RectInt* rect)) {
    cmdbuf_draw_occlusion_mesh_u6(cmdbuf_m_ptr(self), rect);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::Internal_DispatchCompute_Injected(System.IntPtr,System.IntPtr,System.Int32,System.Int32,System.Int32,System.Int32)",
              void, cmdbuf_dispatch_compute_u6,
              (intptr_t self, intptr_t shader, int32_t kernel, int32_t gx, int32_t gy, int32_t gz)) {
    (void)shader;
    (void)gx;
    (void)gy;
    (void)gz;
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::DispatchCompute;
        c.id0 = kernel;
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::Internal_DispatchCompute(UnityEngine.ComputeShader,System.Int32,System.Int32,System.Int32,System.Int32)",
              void, cmdbuf_dispatch_compute,
              (Il2CppObject* self, Il2CppObject* shader, int32_t kernel, int32_t gx, int32_t gy, int32_t gz)) {
    cmdbuf_dispatch_compute_u6(cmdbuf_m_ptr(self), managed::cached_ptr(shader), kernel, gx, gy, gz);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::Internal_SetComputeConstantComputeBufferParam_Injected(System.IntPtr,System.IntPtr,System.Int32,System.IntPtr,System.Int32,System.Int32)",
              void, cmdbuf_set_compute_cbuf_param_u6,
              (intptr_t self, intptr_t shader, int32_t name_id, intptr_t buf, int32_t offset, int32_t size)) {
    (void)shader;
    (void)buf;
    (void)offset;
    (void)size;
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::SetComputeParam;
        c.id0 = name_id;
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::Internal_SetComputeConstantComputeBufferParam(UnityEngine.ComputeShader,System.Int32,UnityEngine.ComputeBuffer,System.Int32,System.Int32)",
              void, cmdbuf_set_compute_cbuf_param,
              (Il2CppObject* self, Il2CppObject* shader, int32_t name_id, Il2CppObject* buf, int32_t offset,
               int32_t size)) {
    cmdbuf_set_compute_cbuf_param_u6(cmdbuf_m_ptr(self), managed::cached_ptr(shader), name_id,
                                     compute_buffer_m_ptr(buf), offset, size);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::Internal_SetComputeTextureParam_Injected(System.IntPtr,System.IntPtr,System.Int32,System.Int32,UnityEngine.Rendering.RenderTargetIdentifier&,System.Int32,UnityEngine.Rendering.RenderTextureSubElement)",
              void, cmdbuf_set_compute_tex_param_u6,
              (intptr_t self, intptr_t shader, int32_t kernel, int32_t name_id, const RenderTargetIdentifier* rt,
               int32_t mip, int32_t element)) {
    (void)shader;
    (void)mip;
    (void)element;
    if (auto* cb = lookup_cmdbuf(self)) {
        CommandBufferData::Cmd c{};
        c.kind = CommandBufferData::CmdKind::SetComputeParam;
        c.id0 = kernel;
        c.id1 = name_id;
        if (rt) c.rt0 = *rt;
        cb->commands.push_back(std::move(c));
    }
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::Internal_SetComputeTextureParam(UnityEngine.ComputeShader,System.Int32,System.Int32,UnityEngine.Rendering.RenderTargetIdentifier&,System.Int32,UnityEngine.Rendering.RenderTextureSubElement)",
              void, cmdbuf_set_compute_tex_param,
              (Il2CppObject* self, Il2CppObject* shader, int32_t kernel, int32_t name_id,
               const RenderTargetIdentifier* rt, int32_t mip, int32_t element)) {
    cmdbuf_set_compute_tex_param_u6(cmdbuf_m_ptr(self), managed::cached_ptr(shader), kernel, name_id, rt, mip, element);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::InternalSetComputeBufferData_Injected(System.IntPtr,System.IntPtr,System.Array,System.Int32,System.Int32,System.Int32,System.Int32)",
              void, cmdbuf_set_compute_buffer_data_u6,
              (intptr_t self, intptr_t buf, Il2CppArray* data, int32_t managed_start, int32_t buf_start, int32_t count,
               int32_t elem_size)) {
    (void)self;
    copy_to_compute_buffer(compute_buffer_table().lookup(buf), data, managed_start, buf_start, count, elem_size);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::InternalSetComputeBufferData(UnityEngine.ComputeBuffer,System.Array,System.Int32,System.Int32,System.Int32,System.Int32)",
              void, cmdbuf_set_compute_buffer_data,
              (Il2CppObject* self, Il2CppObject* buf, Il2CppArray* data, int32_t managed_start, int32_t buf_start,
               int32_t count, int32_t elem_size)) {
    cmdbuf_set_compute_buffer_data_u6(cmdbuf_m_ptr(self), compute_buffer_m_ptr(buf), data, managed_start, buf_start,
                                      count, elem_size);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::CreateGPUFence_Internal_Injected(System.IntPtr,UnityEngine.Rendering.GraphicsFenceType,UnityEngine.Rendering.SynchronisationStageFlags)",
              intptr_t, cmdbuf_create_gpu_fence_u6, (intptr_t self, int32_t fence_type, int32_t stage)) {
    (void)fence_type;
    (void)stage;
    if (auto* cb = lookup_cmdbuf(self)) cb->commands.push_back({CommandBufferData::CmdKind::CreateFence});
    // SystemInfo.supportsGraphicsFence is false; returning 0 makes GraphicsFence.InitPostAllocation() use
    // GetPlatformNotSupportedVersion() so GraphicsFence.passed is immediately true instead of hanging forever.
    return 0;
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::CreateGPUFence_Internal(UnityEngine.Rendering.GraphicsFenceType,UnityEngine.Rendering.SynchronisationStageFlags)",
              intptr_t, cmdbuf_create_gpu_fence, (Il2CppObject* self, int32_t fence_type, int32_t stage)) {
    return cmdbuf_create_gpu_fence_u6(cmdbuf_m_ptr(self), fence_type, stage);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::WaitOnGPUFence_Internal_Injected(System.IntPtr,System.IntPtr,UnityEngine.Rendering.SynchronisationStageFlags)",
              void, cmdbuf_wait_gpu_fence_u6, (intptr_t self, intptr_t fence_ptr, int32_t stage)) {
    (void)fence_ptr;
    (void)stage;
    if (auto* cb = lookup_cmdbuf(self)) cb->commands.push_back({CommandBufferData::CmdKind::WaitFence});
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBuffer::WaitOnGPUFence_Internal(System.IntPtr,UnityEngine.Rendering.SynchronisationStageFlags)",
              void, cmdbuf_wait_gpu_fence, (Il2CppObject* self, intptr_t fence_ptr, int32_t stage)) {
    cmdbuf_wait_gpu_fence_u6(cmdbuf_m_ptr(self), fence_ptr, stage);
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBufferExtensions::Internal_SwitchIntoFastMemory(UnityEngine.Rendering.CommandBuffer,UnityEngine.Rendering.RenderTargetIdentifier&,UnityEngine.Rendering.FastMemoryFlags,System.Single,System.Boolean)",
              void, cmdbuf_ext_switch_into_fast_memory,
              (Il2CppObject* cmd, const RenderTargetIdentifier* rid, int32_t flags, float residency,
               bool copy_contents)) {
    (void)cmd;
    (void)rid;
    (void)flags;
    (void)residency;
    (void)copy_contents;
}

RADICAL_ICALL("UnityEngine.Rendering.CommandBufferExtensions::Internal_SwitchOutOfFastMemory(UnityEngine.Rendering.CommandBuffer,UnityEngine.Rendering.RenderTargetIdentifier&,System.Boolean)",
              void, cmdbuf_ext_switch_out_of_fast_memory,
              (Il2CppObject* cmd, const RenderTargetIdentifier* rid, bool copy_contents)) {
    (void)cmd;
    (void)rid;
    (void)copy_contents;
}

RADICAL_ICALL("UnityEngine.Rendering.GraphicsFence::GetVersionNumber(System.IntPtr)", int32_t,
              graphics_fence_get_version, (intptr_t fence_ptr)) {
    return fence_ptr ? 1 : 0;
}

namespace radical::render {

CameraBlits::~CameraBlits() {
    for (auto* texture : textures_) {
        flush_deferred_blit_for(texture);
        release_temporary(texture);
    }
}

void CameraBlits::execute(Camera* camera, RenderTexture* target) {
    // Simple full-surface blits between a texture camera and temporary 2D targets.
    // Skip an unsupported buffer as a unit so later commands never read partial results.
    constexpr int kBeforeForwardAlpha = 16;
    constexpr int kCurrentActive = 1, kCameraTarget = 2, kPropertyName = -4;
    using Kind = CommandBufferData::CmdKind;
    if (!camera || !target || target->is_destroyed()) return;
    auto* saved = active_target();
    const Rect viewport = pixel_viewport();
    std::unordered_map<int, RenderTexture*> temps;
    // BuiltinRenderTextureType.CurrentActive tracks the active render target as Blit commands
    // update it (e.g., chained blur pyramids), whereas CameraTarget always refers to `target`.
    RenderTexture* current = target;
    auto resolve = [&](const RenderTargetIdentifier& id) -> RenderTexture* {
        if (id.type == kCameraTarget) return target;
        if (id.type == kCurrentActive) return current;
        auto it = temps.find(id.name_id);
        return it != temps.end() ? it->second : nullptr;
    };
    auto supported = [](const RenderTargetIdentifier& id) {
        return (id.type == kCurrentActive || id.type == kCameraTarget || id.type == kPropertyName) &&
               id.mip_level == 0 && id.depth_slice <= 0;
    };
    auto& gp = global_properties();
    for (const auto& ref : camera->command_buffers) {
        if (ref.event != kBeforeForwardAlpha) continue;
        auto* buffer = cmdbuf_table().lookup(ref.handle);
        if (!buffer || buffer->execution_flags != 0) continue;
        // Validate in recording order. Missing, released or aliased targets
        // must not result in stale pooled pixels being published as a global.
        std::vector<int> allocated;
        auto live = [&](int id) { return std::find(allocated.begin(), allocated.end(), id) != allocated.end(); };
        auto readable = [&](const RenderTargetIdentifier& id) {
            return supported(id) && (id.type != kPropertyName || live(id.name_id));
        };
        auto supported_command = [&](const auto& c) {
            if (!c.supported) return false;
            switch (c.kind) {
                case Kind::BeginSample:
                case Kind::EndSample:
                case Kind::SetGlobalVector:
                case Kind::SetGlobalFloat: return true;
                case Kind::GetTempRT:
                    if (live(c.id0) || c.filter < 0 || c.filter > 2) return false;
                    allocated.push_back(c.id0);
                    return true;
                case Kind::ReleaseTempRT: {
                    auto it = std::find(allocated.begin(), allocated.end(), c.id0);
                    if (it == allocated.end()) return false;
                    allocated.erase(it);
                    return true;
                }
                case Kind::SetGlobalTexture: return readable(c.rt0) && (c.id1 == 0 || c.id1 == 3);
                case Kind::BlitIdentifier:
                    return readable(c.rt0) && readable(c.rt1) && c.rt1.type == kPropertyName &&
                           (c.rt0.type != kPropertyName || c.rt0.name_id != c.rt1.name_id) &&
                           (!c.id1 || fast_object_cast<Material>(find_object(c.id1)));
                default: return false;
            }
        };
        bool valid = true;
        for (const auto& c : buffer->commands) {
            if (!supported_command(c)) {
                valid = false;
                break;
            }
        }
        if (!valid) continue;
        temps.clear();
        for (const auto& c : buffer->commands) {
            switch (c.kind) {
                case Kind::GetTempRT: {
                    const int w = c.vval.x > 0 ? int(c.vval.x) : target->width;
                    const int h = c.vval.y > 0 ? int(c.vval.y) : target->height;
                    auto* rt = get_temporary(w, h, c.id1, 0, 1, 1, 0, 2, 1);
                    if (rt) {
                        rt->filter = c.filter;
                        temps[c.id0] = rt;
                        textures_.push_back(rt);
                        // Unity keeps both the temporary name and any SetGlobalTexture aliases
                        // bound to this object after release, even as the pool reuses it.
                        gp.set_texture(c.id0, rt);
                    }
                    break;
                }
                case Kind::ReleaseTempRT: {
                    auto it = temps.find(c.id0);
                    if (it != temps.end()) {
                        auto* rt = it->second;
                        flush_deferred_blit_for(rt);
                        release_temporary(rt);
                        textures_.erase(std::remove(textures_.begin(), textures_.end(), rt), textures_.end());
                        if (current == rt) current = target;
                        temps.erase(it);
                    }
                    break;
                }
                case Kind::SetGlobalVector: {
                    const float v[4] = {c.vval.x, c.vval.y, c.vval.z, c.vval.w};
                    gp.set_vector(c.id0, v);
                    break;
                }
                case Kind::SetGlobalFloat: gp.set_float(c.id0, c.fval); break;
                case Kind::BlitIdentifier: {
                    auto* src = resolve(c.rt0);
                    auto* dst = resolve(c.rt1);
                    auto* mat = c.id1 ? fast_object_cast<Material>(find_object(c.id1)) : nullptr;
                    if (!src || !dst || src == dst) break;
                    const int main_tex = property_id("_MainTex");
                    const auto* before = mat ? mat->props.find(main_tex) : nullptr;
                    const bool had_texture = before != nullptr;
                    const PropValue old = before ? *before : PropValue{};
                    blit(src, dst, mat, c.id0);
                    current = dst;
                    if (mat) {
                        if (had_texture) mat->props.set_value(main_tex, old);
                        else mat->props.erase(main_tex);
                    }
                    break;
                }
                case Kind::SetGlobalTexture:
                    if (auto* t = resolve(c.rt0)) gp.set_texture(c.id0, t);
                    break;
                default: break;
            }
        }
    }
    if (active_target() != saved) {
        set_active_target(saved);
        gl_viewport(viewport);
    }
}

}  // namespace radical::render
