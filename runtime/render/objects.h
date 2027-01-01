// The render-side native objects: Texture, Texture2D, RenderTexture, Mesh, Shader, Material,
// and MaterialPropertyBlock (not a UnityEngine.Object: managed code holds its pointer in m_Ptr).
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "core/object.h"
#include "gfx/device.h"
#include "render/matrix.h"
#include "render/properties.h"
#include "render/shader.h"
#include "render/skinning.h"
#include "serialize/deferred_source.h"

namespace radical::serialize {
class AssetDatabase;
namespace unity {
struct Texture2D;
}  // namespace unity
}  // namespace radical::serialize

namespace radical::render {

class Renderer;

// Monotonic counter bumped whenever any Texture retires or changes its sampled size/dimensions or sampling state.
uint64_t texture_state_generation() noexcept;
void bump_texture_state_generation() noexcept;
// Scoped counter bumped only for Texture2D/Cubemap (or generic bump_texture_state_generation()) mutations,
// unaffected by RenderTexture / ScriptTexture churn (e.g. temporary post-process RenderTextures).
uint64_t texture_asset_state_generation() noexcept;
void bump_render_texture_state_generation() noexcept;
inline void bump_texture_state_generation_for(const Object* t) noexcept {
    if (!t || t->class_id == ClassID::Texture2D || t->class_id == ClassID::Cubemap) {
        bump_texture_state_generation();
    } else {
        bump_render_texture_state_generation();
    }
}

class Texture : public Object {
public:
    ~Texture() override {
        bump_texture_state_generation_for(this);
        begin_destroy();
    }
    int width = 0;
    int height = 0;
    int mip_count = 1;
    int32_t graphics_format = 8;  // GraphicsFormat
    int filter = 1;               // FilterMode: 0 Point, 1 Bilinear, 2 Trilinear
    int wrap_u = 0, wrap_v = 0, wrap_w = 0;  // TextureWrapMode
    int aniso = 1;
    float mip_bias = 0;
    // The device texture to sample, made or updated on demand. Null if there is none.
    virtual gfx::Texture* gpu() = 0;
    // Current resident, up-to-date device texture without triggering an upload. Null if absent, dirty, or evicted.
    virtual gfx::Texture* resident_gpu() const { return nullptr; }
    gfx::Sampler sampler() const;
    // The size shaders see (_TexelSize): the device texture's. width and height stay Unity's logical size, which
    // Texture.width, sprite rects and UVs use; the two differ only for a Texture2D over the device's size limit,
    // uploaded from a smaller mip (Texture2D::gpu()).
    virtual void sampled_size(int& w, int& h) const {
        w = width;
        h = height;
    }
    // UnityEngine.Rendering.TextureDimension: 2=Tex2D, 3=Tex3D, 4=Cube, 5=Tex2DArray, 6=CubeArray.
    virtual int32_t texture_dimension() const { return 2; }
    virtual bool is_readable() { return false; }

protected:
    Texture(ClassID id, DeferRegister) : Object(id, DeferRegister{}) {}
};

class Texture2D final : public Texture {
public:
    Texture2D() : Texture(ClassID::Texture2D, DeferRegister{}) { register_object(); }
    ~Texture2D() override;
    void on_retire() override;
    int32_t texture_format = 4;  // TextureFormat
    bool readable = true;
    // CPU copy, RGBA8 or RGBA16F rows bottom first (Unity's row order) for run-time textures; the decoded
    // device data for loaded ones until uploaded.
    std::vector<uint8_t> pixels;
    gfx::Format pixel_format = gfx::Format::RGBA8;
    bool pixels_have_mips = false;  // loaded data: every mip; run-time pixels: mip 0 only
    // The mip `pixels` start at: 0, or for a non-readable texture over the device's size limit, the first mip that
    // fits (load_source() reads from there; gpu() decodes a block format the device can't sample to RGBA8).
    int pixels_level = 0;
    bool dirty = true;
    // The frame (player::state.frame_count) in which the device texture last couldn't be made: it is
    // tried again from the next frame, not at every use of this one.
    int64_t upload_failed_frame = INT64_MIN;
    std::unique_ptr<gfx::Texture> tex;
    // A texture from a serialized file: its pixels are read on first use.
    // Stored as (file, path_id) rather than ObjectHandle so releasing a level file's object table
    // never leaves a dangling ObjectInfo*.
    serialize::ObjectRef source;
    serialize::DeferredSourceInfo source_info;
    bool source_loaded = false;
    // Header checked at first deserialize against one open bound pack. Never keep an ObjectInfo*
    // here, as the source's object table may be released between uploads.
    struct {
        const serialize::SerializedFile* file = nullptr;
        uint32_t generation = 0;
        uint32_t index = 0;
    } bound_header;
    // A texture pack's stand-in (render/texture_pack.h): the source's index, or -1. It has no
    // pixels; equivalent draws go to its pages, and anything else decodes the source.
    int32_t pack_source = -1;
    // Texels from a texture substitution pack (render/texture_subst.h): the stored size and mips `pixels` hold, in
    // pixel_format, uploaded as they are. 0: none (the asset's own data, or run-time pixels). width and height stay
    // the asset's logical size.
    int stored_width = 0, stored_height = 0, stored_mips = 0;
    // The device's memory image of the stored texels, staged ahead of the upload (texture_subst.h) or decoded into a
    // temporary device scratch buffer: `pixels` are then empty. When `staged_image_linear` is false, upload_stored
    // copies it whole via gfx::Device::upload_device_image; when true, it holds a linear mip chain uploaded via
    // update_texture and released immediately afterwards.
    std::unique_ptr<gfx::DeviceImage> staged_image;
    bool staged_image_linear = false;
    void clear_stored() {
        stored_width = stored_height = stored_mips = 0;
        staged_image.reset();
        staged_image_linear = false;
    }
    enum class UploadOrigin : uint8_t { Game = 0, ScenePrewarm = 1, TilemapPrewarm = 2 };
    UploadOrigin upload_origin = UploadOrigin::Game;
    bool prewarm_from_inactive = false;
    bool cold_evicted = false;  // set by cold-LRU CDRAM reclaim; cleared on next successful upload
    // A load-phase texture can miss the upload budget even on the recorded route.
    // Keep its read-ahead eligible for that scene only, without granting eviction rights.
    int32_t deferred_prewarm_scene = 0;
    bool prewarm_deferred_for(int32_t scene) const {
        return scene != 0 && deferred_prewarm_scene == scene && !source_loaded && !tex && pack_source < 0;
    }
    int32_t prewarm_scene_handle = 0;
    // 1-based render frame (render::frame_number() + 1) when gpu() last returned a resident GPU
    // texture for sampling; 0 means never drawn since creation or last eviction.
    uint32_t last_used_frame = 0;

    // Revokes optional-prewarm eviction eligibility whenever script/runtime code mutates this
    // texture's contents (Apply, SetPixels*, LoadImage, ReadPixels, GetWritableImageData,
    // Reinitialize), detaching any serialized asset source so eviction can never discard generated
    // pixels and reload stale serialized data.
    void revoke_prewarm_eviction(bool content_mutated = true) {
        upload_origin = UploadOrigin::Game;
        prewarm_from_inactive = false;
        prewarm_scene_handle = 0;
        deferred_prewarm_scene = 0;
        if (content_mutated) {
            source = {};
            bound_header = {};
            source_loaded = true;
            cold_evicted = false;
        }
    }

    // Resources.UnloadAsset: frees the device copy and the CPU pixels of a texture that is still its asset's data (a
    // serialized source no script has changed), so the next use reads and uploads it again. The object, its size and
    // every reference to it stay valid, and anything that reads it (a draw, GetPixels, a SetPixels write) brings the
    // data back. This differs on purpose from Unity's documentation, which says an unloaded asset's existing
    // references become invalid: here they keep working. False, with nothing changed, for a texture
    // with no asset to come back from (made at run time, or changed by a script), a texture pack stand-in, or one a
    // pass being drawn holds.
    bool unload_asset_data();
    gfx::Texture* gpu() override;
    gfx::Texture* resident_gpu() const override {
        if (dirty || cold_evicted || pack_source >= 0 || (source && !source_loaded)) return nullptr;
        return tex.get();
    }
    // Optional prewarm upload: allocates strictly in fast texture memory (CDRAM) without invoking
    // reclaim handlers or falling back to slower memory (LPDDR). On failure, leaves the texture
    // cleanly unloaded (no upload_failed_frame poison, no leaked CPU pixels for non-readable assets).
    gfx::Texture* prewarm_gpu();
    // Makes `pixels` a logical-size RGBA8 copy for a CPU write (SetPixels and the like), dropping stored texels.
    // True if it had to make a new one (its texels zero).
    bool cpu_rgba8();
    // The w x h texels at (x, y) of mip 0 as RGBA8, rows bottom first (GetPixels): a readable texture's CPU copy (its
    // asset's data read first if it hasn't been), RGBA8/BGRA8/R8/A8/RG8/RGBA16F/RGBA32F or a block format bc_decode
    // takes. False for a texture that isn't readable, holds substituted texels, a format it can't read, or a region
    // outside the texture.
    bool read_rgba8(int x, int y, int w, int h, std::vector<uint8_t>& out);
    // True when mip 0 of this readable texture is held in a directly-readable uncompressed CPU format covering
    // [x, x+w) x [y, y+h) (loading a lazy serialized source if needed).
    bool can_read_uncompressed_mip0(int x, int y, int w, int h);
    // Zero-allocation read of w x h texels at (x, y) of mip 0 directly into caller-provided buffers (w * h * 4 bytes
    // for RGBA8, w * h Colors for read_colors_into, or a single Color for read_pixel_color). Uncompressed formats
    // (RGBA8, BGRA8, R8, A8, RG8, RGBA16F, RGBA32F) perform zero heap allocations; block-compressed formats decode.
    bool read_rgba8_into(int x, int y, int w, int h, uint8_t* out);
    bool read_colors_into(int x, int y, int w, int h, Color* out);
    bool read_pixel_color(int x, int y, Color& out);
    // isReadable. An asset a substitution pack lists as approved readable is loaded first, so the answer is the one the
    // texture keeps: not readable once its stored texels are in, readable if the pack refused them.
    bool is_readable() override;
    gfx::Texture* upload_stored(gfx::Device* dev, bool fast_memory_only = false, bool no_reclaim = false,
                                bool allow_staged_retry = true);
    // Resizes the CPU copy to w x h RGBA8 or RGBA16F (mips as asked), filled with `fill`.
    void reinitialize(int w, int h, bool mips, uint32_t fill_rgba);
    // Decodes PNG or JPEG bytes into the texture. False if they don't decode.
    bool load_image(const uint8_t* data, size_t size, bool mark_non_readable);
    // What a successful LoadImage leaves: w x h RGBA32 pixels (bottom row first), its mips as the
    // texture had them, readable. Shared by load_image and texture packs' stand-ins.
    void set_loaded_image(int w, int h, std::vector<uint8_t> pixels);
    void apply(bool update_mips, bool make_non_readable);
    void load_source();
    void sampled_size(int& w, int& h) const override;

private:
    gfx::Texture* gpu_upload(bool fast_memory_only, bool no_reclaim, bool allow_staged_retry = true);
    void load_source_pixels(serialize::AssetDatabase& db, const serialize::unity::Texture2D& t);
    bool stream_upload(gfx::Device* dev, bool fast_memory_only = false, bool no_reclaim = false);
};

class Cubemap final : public Texture {
public:
    Cubemap() : Texture(ClassID::Cubemap, DeferRegister{}) { register_object(); }
    ~Cubemap() override;
    void on_retire() override;
    gfx::Texture* gpu() override;
    gfx::Texture* resident_gpu() const override { return tex.get(); }
    int32_t texture_dimension() const override { return 4; }
    bool is_readable() override { return readable; }
    bool readable = true;
    serialize::ObjectRef source;
    serialize::DeferredSourceInfo source_info;

private:
    std::unique_ptr<gfx::Texture> tex;
    int64_t upload_failed_frame = INT64_MIN;
};

struct RenderTextureDescriptor {
    int32_t width = 0, height = 0, msaa = 1, volume = 1, mips = 1, gformat = 0, stencil = 0, depth = 0, dimension = 2,
            shadow = 2, vr = 0, memoryless = 0;
    uint32_t flags = 0;
};

class RenderTexture final : public Texture {
public:
    RenderTexture() : Texture(ClassID::RenderTexture, DeferRegister{}) {
        wrap_u = wrap_v = wrap_w = 1;  // Clamp. Texture2D starts at Repeat.
        register_object();
    }
    ~RenderTexture() override;
    void on_retire() override;
    int32_t color_format = 8;   // GraphicsFormat, None for depth-only
    int32_t depth_format = 0;   // GraphicsFormat of the depth/stencil buffer, None for none
    int32_t stencil_format = 0;
    int msaa = 1;
    int volume_depth = 1;
    int dimension = 2;          // TextureDimension
    bool use_mipmap = false;
    bool auto_generate_mips = true;
    bool srgb = false;
    bool sample_depth = false;
    int shadow_sampling = 2;    // ShadowSamplingMode.None
    uint32_t creation_flags = 0;
    int vr_usage = 0;
    int memoryless = 0;
    bool temporary = false;
    bool temporary_in_use = false;
    int temporary_last_used = 0;  // frame
    std::unique_ptr<gfx::Texture> color;
    std::unique_ptr<gfx::Texture> depth;
    // The colour format and mip count last requested from the device when `color` was made, so a backend that
    // substitutes another format or clamps mips (e.g. sceGxm drawing non-RGBA8 targets as RGBA8 and forcing mips = 1)
    // does not cause every later create() to reallocate.
    gfx::Format created_color_format = gfx::Format::Unknown;
    int32_t created_gformat = 0;
    int created_mips = 0;

    // RenderTexture.Release(): IsCreated is false from then on, and the device textures go at the frame's end (a
    // draw queued earlier in the frame may still read them), unless Create() or a use brings it back first.
    bool released = false;
    // Opaque RenderBuffer pair issued for this allocation (or temporary pool checkout).
    uintptr_t buffer_token = 0;

    bool created() const { return color || depth; }
    // True when every requested attachment exists and matches current width/height/format (no stale or missing color/depth).
    bool attachments_ready() const;
    bool is_created() const { return created() && !released; }  // RenderTexture.IsCreated
    void apply_descriptor(const RenderTextureDescriptor& d);
    bool create();  // (re)creates the device textures if missing or the size/format changed
    bool create_on(gfx::Device* dev, bool fast_memory_only = false, bool no_reclaim = false);
    void release();
    gfx::Texture* gpu() override;
    gfx::Texture* resident_gpu() const override {
        if (released || !attachments_ready()) return nullptr;
        if (color) return color.get();
        return (depth && depth->desc.sample_depth) ? depth.get() : nullptr;
    }
    int32_t texture_dimension() const override { return dimension; }
};

// Mesh data as the GPU and the CPU both read it: one vertex channel, or one submesh's indices.
// Immutable once made, and shared: every mesh whose channel (or submesh) has the same bytes in
// the same format points at the same blob (they're interned, with a reference count). Uploaded
// on first draw into the shared geometry pool (render/geometry_pool.h), once for all its meshes.
struct MeshBlob {
    enum Kind : uint8_t { Vertex = 0, Indices = 1 };  // Indices + MeshTopology for index data
    uint32_t refs = 0;
    uint32_t size = 0;  // bytes of data()
    union {
        uint32_t hash = 0;  // kInterned blobs: content hash
        uint32_t capacity;  // uninterned CPU blobs: allocated payload bytes (>= size)
    };
    gfx::AttribFormat format = gfx::AttribFormat::Float32;  // indices: UInt16 or UInt32
    uint8_t dim = 1;    // components per element (indices: 1)
    uint8_t kind = Vertex;
    uint8_t flags = 0;  // kUploaded, kNoCpuData, kInterned
    uint16_t gpu_page = 0;
    uint16_t gpu_gen = 0;
    uint32_t gpu_offset = 0;
    static constexpr uint8_t kUploaded = 1, kNoCpuData = 2, kInterned = 4;

    const uint8_t* data() const { return reinterpret_cast<const uint8_t*>(this + 1); }
    size_t element_bytes() const { return gfx::attrib_format_bytes(format) * dim; }
    uint32_t count() const { return uint32_t(size / element_bytes()); }  // elements (vertices or indices)
    // Up to four components, zero padded. Requires CPU data and a valid vertex index.
    void read_floats(size_t vertex, float (&out)[4]) const;
    int topology() const { return kind - Indices; }
};
static_assert(sizeof(MeshBlob) == 24, "MeshBlob header");

// How a mesh channel reaches the device: its vertex input semantic (and TEXCOORD index), and
// the stride of its device copy (elements padded to 4 bytes).
gfx::Semantic mesh_channel_semantic(int ch, uint8_t& index);
uint32_t mesh_gpu_stride(const MeshBlob* b);

// Live mesh blobs, for the stats log.
struct MeshBlobStats {
    size_t blobs = 0, data_bytes = 0, uploaded = 0;
    HeapBytes heap;  // the blobs and the table that interns them
};
MeshBlobStats mesh_blob_stats();

// A UnityEngine.Mesh. Unity's semantics, stored compactly: vertex channels only when set, each
// in the format it was given and shared with identical channels of other meshes (MeshBlob);
// indices per submesh the same way (16-bit when they fit). The device copy is made on first
// draw, per blob, in the shared geometry pool; there are no per-mesh device buffers.
//
// UploadMeshData(markNoLongerReadable) frees the mesh's CPU data, as Unity does: the mesh then
// draws from device copies of its own, and every read or write of its data fails as in Unity.
class Mesh final : public Object {
public:
    Mesh() : Object(ClassID::Mesh, DeferRegister{}) { register_object(); }
    ~Mesh() override;
    void on_retire() override;
    static constexpr int kChannels = 14;  // VertexAttribute: Position, Normal, Tangent, Color,
                                          // TexCoord0..7, BlendWeight, BlendIndices

    int vertex_count() const { return vertex_count_; }
    uint16_t channel_mask() const { return channel_mask_; }
    bool has_channel(int ch) const { return ch >= 0 && ch < kChannels && ((channel_mask_ >> ch) & 1); }
    // The channel's blob (its format, dimension and, while readable, its data); null if absent.
    const MeshBlob* channel(int ch) const;
    const std::vector<Matrix4>& bind_poses() const;
    void set_bind_poses(const std::vector<Matrix4>& poses);
    // Returns the single bone index `k >= 0` when every vertex binds solely to bone `k` with
    // positive finite weight (no CPU vertex deformation needed; cached per revision), or -1.
    int32_t rigid_single_bone_index() const;
    // True when `rigid_single_bone_index() >= 0`.
    bool is_rigid_single_bone() const;
    void set_bone_bounds(const std::vector<BoneBounds>& bounds);
    const std::vector<BoneBounds>& bone_bounds() const;
    // SetArrayForChannel: count elements of format x dim. count 0 removes the channel (all
    // vertices, for the position channel). Other channels must match the vertex count. New
    // positions recalculate the bounds when asked (Unity's default); otherwise the submeshes'
    // bounds stay as they were.
    void set_channel(int ch, gfx::AttribFormat format, int dim, const uint8_t* data, int count,
                     bool recalculate_bounds = false);
    // GetAllocArrayFromChannel: the channel converted to format x dim (missing components 0).
    // False if the mesh isn't readable; an absent channel gives an empty array.
    bool get_channel(int ch, gfx::AttribFormat format, int dim, std::vector<uint8_t>& out) const;

    int submesh_count() const { return submesh_count_; }
    void set_submesh_count(int n);  // new submeshes are empty triangle lists
    // SetIndices: submesh < 0 means the only one (subMeshCount becomes 1).
    void set_indices(int submesh, int topology, const uint32_t* idx, int count, bool calc_bounds, int base_vertex);
    // GetIndices, as given to set_indices (quads stay quads); false if not readable.
    bool get_indices(int submesh, bool apply_base_vertex, std::vector<uint32_t>& out) const;
    // For the engine's own CPU users (the batcher, texture pack copies): the data whatever `readable` says, while the
    // CPU copies exist (or can be materialized from a demand-loaded serialized source).
    bool has_cpu_data() const;
    // Ensures CPU vertex/index blobs are resident: materializes a demand-loaded mesh or reloads an
    // automatically post-upload-dropped non-readable asset mesh (preserving revision). False if CPU
    // data was explicitly dropped or cannot be reloaded.
    bool ensure_cpu_data() const;
    // Materializes a demand-loaded serialized mesh's vertex/index/skinning blobs on first use.
    void ensure_loaded() const;
    bool is_source_loaded() const { return source_loaded_; }
    bool read_channel(int ch, gfx::AttribFormat format, int dim, std::vector<uint8_t>& out) const;
    bool read_indices(int submesh, bool apply_base_vertex, std::vector<uint32_t>& out) const;
    const MeshBlob* indices(int submesh) const;  // null for an empty submesh
    int topology(int submesh) const;
    int32_t base_vertex(int submesh) const;
    void submesh_bounds(int submesh, Vector3& center, Vector3& extents) const;
    void set_submesh_bounds(int submesh, const Vector3& center, const Vector3& extents);

    // Unity 6 low-level vertex/index buffer and submesh descriptor API (SetVertexBufferParams,
    // SetVertexBufferData, SetIndexBufferParams, SetIndexBufferData, SetSubMesh).
    struct VertexAttributeDesc {
        int32_t attribute = 0;  // UnityEngine.Rendering.VertexAttribute (0..kChannels-1)
        int32_t format = 0;     // UnityEngine.Rendering.VertexAttributeFormat (gfx::AttribFormat)
        int32_t dimension = 0;  // 1..4
        int32_t stream = 0;     // 0..3
    };
    struct SubMeshDesc {
        Vector3 bounds_center{0, 0, 0};
        Vector3 bounds_extents{0, 0, 0};
        int32_t topology = 0;
        int32_t index_start = 0;
        int32_t index_count = 0;
        int32_t base_vertex = 0;
        int32_t first_vertex = 0;
        int32_t vertex_count = 0;
    };
    void set_vertex_buffer_params(int32_t vertex_count, const VertexAttributeDesc* attrs, size_t attr_count);
    void set_vertex_buffer_data(int32_t stream, const void* src_bytes, size_t dst_byte_offset, size_t byte_count,
                                int32_t update_flags);
    int32_t vertex_buffer_stride(int32_t stream) const;
    int32_t vertex_attribute_offset(int32_t attr) const;
    int32_t vertex_attribute_stream(int32_t attr) const;
    void set_index_buffer_params(int32_t index_count, int32_t index_format);
    void set_index_buffer_data(const void* src_bytes, size_t dst_byte_offset, size_t byte_count,
                               int32_t update_flags);
    void set_submesh(int32_t index, const SubMeshDesc& desc, int32_t update_flags);
    SubMeshDesc get_submesh(int32_t index) const;
    uint32_t submesh_index_start(int32_t index) const;

    bool static_batch_bounds(int first, int count, Vector3& center, Vector3& extents);
    // True when every vertex has the same position (TextMeshPro's main mesh when all its glyphs come from fallback
    // fonts, an emptied text): its triangles cover no pixel. False with no vertices or no CPU copy of the positions.
    // Cached per revision.
    bool positions_collapsed() const;

    Vector3 center{0, 0, 0}, extents{0, 0, 0};  // bounds
    // Changes whenever the vertices, indices, submeshes or bounds change through the methods here,
    // to a value no mesh has had before: (mesh, revision) names one state of one mesh's data even
    // after its address is reused. Code that writes center or extents directly calls changed().
    uint64_t revision() const { return revision_; }
    static uint64_t physics3d_revision();
    void watch_physics3d() { physics3d_watched_ = true; }
    void watch_cull() const noexcept { cull_watched_ = true; }
    bool is_cull_dynamic() const noexcept { return cull_dynamic_; }
    void changed() {
        bool bump = false;
        if (cull_watched_ && !cull_dynamic_) {
            cull_dynamic_ = true;
            bump = true;
        }
        revision_ = next_revision(physics3d_watched_, bump);
        dynamic_batch_indices_ = UINT32_MAX;
    }
    bool dynamic = false;  // MarkDynamic: a hint only (every span is written once anyway)
    bool readable = true;

    void recalculate_bounds();
    void recalculate_normals();
    void clear(bool keep_layout);
    // UploadMeshData: makes device copies now. Drop CPU data unless needed for deformation.
    void upload_mesh_data(bool no_longer_readable);

    // Index count after triangle/quad expansion, or zero if the mesh cannot join a CPU batch.
    uint32_t dynamic_batch_index_count();

    // Prepare immutable interleaved indices/weights on first use, per mesh revision.
    bool prepare_gpu_skin();
    // A draw of one submesh from the device copies (made now if needed). False if the mesh has
    // nothing to draw there. The call borrows attribs or the mesh layout until the next geometry() call.
    bool geometry(int submesh, gfx::DrawCall& c, gfx::VertexAttrib (&attribs)[kChannels],
                  const gfx::VertexStream* skinned = nullptr, bool gpu_skin = false);
    // True iff `p` points directly into this non-skinned mesh's cached rigid geo_cache.attribs,
    // which stays valid across an opaque ForwardAdd deferral batch without copying.
    bool has_stable_geo_attribs(const gfx::VertexAttrib* p) const noexcept {
        return extra_ && extra_->bind_poses.empty() && !extra_->geo_cache.skinned && !extra_->geo_cache.gpu_skin &&
               extra_->geo_cache.attrib_count > 0 && p == extra_->geo_cache.attribs;
    }
    // Returns the GPU index buffer slice for `submesh` (uploading if needed). False if empty or failed.
    bool submesh_index_info(int submesh, gfx::Buffer*& index_buffer, bool& index32, gfx::Topology& topology,
                            int32_t& base_vertex, uint32_t& first_index, uint32_t& index_count);
    // Fast path for static-batch coalescing: when all `submeshes` live in a valid packed GPU index
    // buffer with matching topology and base vertex, fills `base_call` once and appends coalesced
    // index ranges into `out_ranges`. Returns false to fall back to per-submesh `submesh_index_info`.
    bool gather_packed_submesh_runs(const int* submeshes, size_t count, gfx::DrawCall& base_call,
                                    gfx::VertexAttrib (&attribs)[kChannels],
                                    std::vector<gfx::DrawIndexRange>& out_ranges);

    // Heap bytes this mesh holds alone: the object and what it owns (not the shared blobs).
    HeapBytes native_bytes() const;
    serialize::ObjectRef source() const;
    void set_source(serialize::ObjectRef r);

private:
    friend struct MeshLoader;
    struct SubMesh {
        MeshBlob* indices = nullptr;
        int32_t base_vertex = 0;
        uint32_t index_count = 0;
        uint8_t topology = 0;
    };
    struct Bounds {
        Vector3 center, extents;
    };
    // What most meshes don't have: channels past the third, submeshes past the first, submesh
    // bounds that no longer follow from the data, and the serialized source.
    struct Extra {
        std::vector<MeshBlob*> channels;
        std::vector<SubMesh> submeshes;
        std::vector<Bounds> submesh_bounds;  // empty while they follow from the data
        std::vector<Matrix4> bind_poses;
        std::vector<BoneBounds> bone_bounds;
        uint64_t bone_bounds_revision = 0;
        mutable uint64_t rigid_single_bone_rev = 0;
        mutable int32_t rigid_single_bone_idx = -1;
        // Contiguous GPU index span holding all submeshes of an immutable multi-submesh mesh in submesh order
        // (zero inter-submesh padding so adjacent static-batch submeshes coalesce into one DrawIndexed range).
        struct PackedIB {
            uint32_t offset = 0;
            uint16_t page = 0xffff;
            uint16_t gen = 0;
            size_t bytes = 0;
            const gfx::Device* dev = nullptr;
            uint64_t pool_gen = 0;
            uint32_t rev = 0;
            bool index32 = false;
            bool attempted = false;
            std::vector<uint32_t> first_index;
            std::vector<uint32_t> index_count;
        } packed_ib;
        struct SkinStream {
            uint64_t revision = 0;
            gfx::Device* device = nullptr;
            std::unique_ptr<gfx::Buffer> buffer;
        } gpu_skin;
        struct GeoCache {
            const gfx::Device* dev = nullptr;
            uint64_t pool_gen = 0;
            uint64_t rev = 0;
            int attrib_count = 0;
            int stream_count = 0;
            gfx::VertexAttrib attribs[kChannels]{};
            gfx::VertexStream streams[kChannels]{};
            bool skinned = false, gpu_skin = false;
            bool sub0_valid = false;
            bool sub0_index32 = false;
            gfx::Topology sub0_topology = gfx::Topology::Triangles;
            uint8_t present_semantics = 0;
            int32_t sub0_base_vertex = 0;
            uint32_t sub0_first_index = 0;
            uint32_t sub0_index_count = 0;
            gfx::Buffer* sub0_index_buffer = nullptr;
        } geo_cache;
        serialize::ObjectRef source;
        serialize::DeferredSourceInfo source_info;

        struct RawVertexAttr {
            int32_t attribute = 0;
            gfx::AttribFormat format = gfx::AttribFormat::Float32;
            int32_t dimension = 0;
            int32_t stream = 0;
            uint32_t offset = 0;
            uint32_t bytes = 0;
        };
        struct RawVertexStream {
            uint32_t stride = 0;
            std::vector<uint8_t> data;
        };
        struct RawBuffers {
            static constexpr int kMaxStreams = 4;
            std::vector<RawVertexAttr> attrs;
            RawVertexStream streams[kMaxStreams];
            int32_t index_count = 0;
            int32_t index_format = 0;  // 0 = UInt16, 1 = UInt32
            std::vector<uint8_t> index_data;
            std::vector<SubMeshDesc> submesh_descs;
            std::vector<uint8_t> submesh_desc_valid;
        };
        std::unique_ptr<RawBuffers> raw_buffers;
    };

    void invalidate_raw_vertex_buffers();
    void invalidate_raw_index_buffers();
    void set_channel_internal(int ch, gfx::AttribFormat format, int dim, const uint8_t* data, int count,
                              bool recalculate_bounds, bool from_raw_vb);
    bool set_indices_internal(int submesh, int topology, const uint32_t* idx, int count, bool calc_bounds,
                              int base_vertex, bool from_raw_ib);
    bool apply_raw_submesh(int32_t index, int32_t update_flags);

    MeshBlob* const* channel_slot(int ch) const;
    void gather(MeshBlob* out[kChannels]) const;
    void scatter(MeshBlob* const in[kChannels]);
    SubMesh* sub(int i);
    const SubMesh* sub(int i) const;
    Extra& extra();
    void release_packed_ib();
    bool try_build_packed_ib();
    bool submesh_index_info_on(gfx::Device* dev, int submesh, gfx::Buffer*& index_buffer, bool& index32,
                               gfx::Topology& topology, int32_t& base_vertex, uint32_t& first_index,
                               uint32_t& index_count);
    void freeze_submesh_bounds();  // stores them before the data they follow from changes
    bool range_bounds(int first, int count, Vector3& center, Vector3& extents) const;
    bool drop_cpu_data(bool preserve_packed_ib = false, bool reuse_uploaded = false);  // false (and nothing changed) if a device copy couldn't be made
    bool reload_from_source();

    MeshBlob* channels_[3] = {};  // the first three present channels, in channel order
    Extra* extra_ = nullptr;
    SubMesh sub0_;
    int32_t vertex_count_ = 0;
    static uint64_t next_revision(bool physics3d = false, bool bump_cull = false);
    uint64_t revision_ = next_revision(false, false);
    uint32_t index_revision_ = 1;  // bumped only when submeshes/indices change (not on bounds-only changed())
    uint32_t dynamic_batch_indices_ = UINT32_MAX;  // unknown until first eligibility check
    mutable uint64_t collapsed_revision_ = 0;  // revision positions_collapsed() last looked at (0: never)
    mutable bool collapsed_ = false;
    uint16_t channel_mask_ = 0;
    uint16_t submesh_count_ = 1;  // Unity: a new or cleared mesh has one (empty) submesh
    bool ever_mutated_ = false;   // true once cleared or overwritten: skip BlobTable interning for dynamic updates
    bool physics3d_watched_ = false;
    mutable bool cull_watched_ = false;
    bool cull_dynamic_ = false;
    mutable bool source_loaded_ = true;        // false for demand-loaded serialized meshes until blobs are read
    mutable bool auto_dropped_ = false;        // true after geometry() drops CPU blobs of a !readable asset mesh
    mutable bool suppress_auto_drop_ = false;  // true after late ensure_cpu_data() reload to avoid reload/drop thrashing
};

class Shader final : public Object {
public:
    Shader() : Object(ClassID::Shader, DeferRegister{}) { register_object(); }
    ~Shader() override;
    void on_retire() override;
    std::shared_ptr<ShaderData> data;
    int maximum_lod = -1;
};

class Material final : public Object {
public:
    Material() : Object(ClassID::Material, DeferRegister{}) { register_object(); }
    ~Material() override;
    void on_retire() override;
    Shader* shader = nullptr;
    PropertySheet props;
    std::vector<std::string> keywords;
    uint64_t keywords_version = 1;
    int render_queue = -1;  // -1: the shader's
    bool enable_instancing = false;
    void touch_keywords() { ++keywords_version; }
    // Fills properties the material doesn't have yet with the shader's defaults.
    void apply_shader_defaults();
    int queue() const {
        if (render_queue >= 0) return render_queue;
        return shader && shader->data ? shader->data->render_queue : 2000;
    }
    // Content hash of shader and properties (UnityEngine.Material.ComputeCRC), cached across
    // calls until the shader or PropertySheet version changes.
    int32_t compute_crc() const;

    // Per-material resolved single-pass variant/program & batching eligibility cache (allocated
    // lazily by renderer.cpp, validated against shader instance id, subshader, device, and keyword
    // generations). Slot 0: no extra_keywords; Slot 1: single extra keyword (e.g. UNITY_UI_CLIP_RECT).
    struct PassDrawPlan;
    struct PassDrawPlanDeleter {
        void operator()(PassDrawPlan*) const;
    };
    struct PassCache {
        uint64_t global_kw_gen = ~uint64_t(0);
        uint64_t mat_kw_ver = 0;
        const ShaderData* sd = nullptr;
        const SubShader* sub = nullptr;
        const gfx::Device* dev = nullptr;
        const ProgramVariant* vs = nullptr;
        const ProgramVariant* ps = nullptr;
        PairPrograms programs;
        size_t mat_kw_count = 0;
        int32_t shader_id = 0;
        int32_t single_pass_index = -1;
        int32_t grab_pass_index = -1;  // preceding GrabPass index when device grabs (-1 when none / no-op)
        bool camera_pass_only = false;
        bool valid_single_pass = false;
        bool batch_checked = false;
        bool allows_cpu_xform = false;
        bool allows_sprite_cpu_xform = false;
        bool allows_geom_batch = false;
        // Cached deferred ForwardAdd batch eligibility (pass_binding.cpp):
        // 0 = unchecked, 1 = disallowed, 2 = pass_ok (CPU only), 3 = pass_ok + GPU instancing (kInstanceRows).
        uint8_t fwdadd_batch_state = 0;
        bool drawable_pass_checked = false;
        bool has_drawable_pass = false;
        // The single camera pass is a ForwardBase pass whose programs read a light input, or whose shader has a
        // ForwardAdd pass: drawn lit (render/lighting.h) through LitPasses when lighting_matters(light_reads).
        bool lit_base = false;
        uint8_t light_reads = 0;  // the selected camera pass's ProgramVariant::light_reads
        // A LitPasses entry: its plans write the light uniforms and bind the light textures.
        bool lit = false;
        uint16_t vs_channel_mask = 0xffffu;
        uint8_t cpu_xform_order[3] = {1, 0, 2};
        std::unique_ptr<PassDrawPlan, PassDrawPlanDeleter> plan_direct;
        std::unique_ptr<PassDrawPlan, PassDrawPlanDeleter> plan_sprite;
        std::unique_ptr<PassDrawPlan, PassDrawPlanDeleter> plan_particle;
        std::unique_ptr<PassDrawPlan, PassDrawPlanDeleter> plan_particle_tex;
    };
    // The lit passes of a material whose camera pass is ForwardBase (renderer.cpp): the base pass without and with
    // VERTEXLIGHT_ON, and the ForwardAdd pass per light type.
    struct LitPasses;
    struct LitPassesDeleter {
        void operator()(LitPasses*) const;
    };
    // Cached PrePassBase + PrePassFinal variants and draw plans for Legacy Deferred rendering (pass_binding.cpp).
    struct LegacyPrepassCache;
    struct LegacyPrepassCacheDeleter {
        void operator()(LegacyPrepassCache*) const;
    };
    // Cached multi-pass Forward variants and draw plans (pass_binding.cpp, lazily allocated only for
    // materials with 2..4 normal camera passes).
    struct MultiPassCache;
    struct MultiPassCacheDeleter {
        void operator()(MultiPassCache*) const;
    };
    // Cached lightmapped Forward variants and draw plans (pass_binding.cpp, lazily allocated only for
    // materials drawn on meshes with a baked lightmap).
    struct ForwardLightmapCache;
    struct ForwardLightmapCacheDeleter {
        void operator()(ForwardLightmapCache*) const;
    };
    // Cached Graphics.Blit pass variants and draw plans (pass_binding.cpp, lazily allocated only
    // for materials submitted through Graphics.Blit).
    struct BlitPassCache;
    struct BlitPassCacheDeleter {
        void operator()(BlitPassCache*) const;
    };
    // Whether a ForwardBase pass drawn through the per-pass loops (DrawMesh items, meshes) reads light inputs, as
    // renderer.cpp's classify_lit_pass found it for these keywords.
    struct LitClass {
        const void* pass = nullptr;
        const void* sd = nullptr;
        uint64_t mat_kw_ver = 0;
        uint64_t ggen = ~uint64_t(0);
        size_t kw_key = 0;
        uint8_t reads = 0;
    };
    struct PassCaches {
        PassCache slots[2];
        std::string slot1_extra_kw;
        std::unique_ptr<LitPasses, LitPassesDeleter> lit;
        std::unique_ptr<LegacyPrepassCache, LegacyPrepassCacheDeleter> legacy_prepass;
        std::unique_ptr<MultiPassCache, MultiPassCacheDeleter> multi_pass;
        std::unique_ptr<ForwardLightmapCache, ForwardLightmapCacheDeleter> forward_lightmap;
        std::unique_ptr<BlitPassCache, BlitPassCacheDeleter> blit_pass;
        LitClass lit_class[2];
        uint8_t lit_class_next = 0;
        // Cached eligibility for opaque static-batch grouping & index-run coalescing (pass_binding.cpp).
        int32_t opaque_coalesce_shader_id = 0;
        const ShaderData* opaque_coalesce_sd = nullptr;
        const SubShader* opaque_coalesce_sub = nullptr;
        uint64_t opaque_coalesce_props_ver = ~uint64_t(0);
        uint64_t opaque_coalesce_global_ver = ~uint64_t(0);
        int opaque_coalesce_queue = -1;
        bool opaque_coalesce_deferred = false;
        bool opaque_coalesce_state_dynamic = true;
        bool opaque_coalesce_ok = false;
        // Cached eligibility for 3D dynamic mesh batching (pass_binding.cpp).
        int32_t dyn_batch3d_shader_id = 0;
        const ShaderData* dyn_batch3d_sd = nullptr;
        const SubShader* dyn_batch3d_sub = nullptr;
        const gfx::Device* dyn_batch3d_dev = nullptr;
        uint64_t dyn_batch3d_kw_ver = ~uint64_t(0);
        uint64_t dyn_batch3d_global_kw_gen = ~uint64_t(0);
        size_t dyn_batch3d_kw_count = 0;
        int dyn_batch3d_queue = -1;
        bool dyn_batch3d_deferred = false, dyn_batch3d_hdr = false, dyn_batch3d_onepass_on = false;
        uint8_t dyn_batch3d_flags = 0;
        uint8_t dyn_batch3d_onepass = 0;
        // Cached canonical draw-equivalence ID (material.cpp: material_draw_equiv_id).
        uint64_t equiv_props_ver = ~uint64_t(0);
        uint64_t equiv_kw_ver = ~uint64_t(0);
        uint64_t equiv_table_epoch = 0;
        size_t equiv_kw_count = 0;
        const Shader* equiv_shader = nullptr;
        int32_t equiv_shader_id = 0;
        int32_t equiv_crc = 0;
        int equiv_queue = -2;
        uint32_t equiv_id = 0;
        uint32_t equiv_rep_index = ~uint32_t(0);
        bool equiv_is_rep = false;
    };
    mutable std::unique_ptr<PassCaches> pass_cache_;

    // Fast-path material teardown tracking (sprite.cpp / ui.cpp): packs into one pointer-sized word
    // (bit 0 = referenced by UI CanvasRenderer/default slot, bit 1 = referenced by 2+ Renderers,
    // upper bits = sole Renderer* when bit 1 is 0) so Material stays <= 192 bytes and retiring
    // per-instance cloned Materials avoids O(N) scans over all live Renderers and CanvasRenderers.
    static constexpr uintptr_t kUiRefBit = 1u;
    static constexpr uintptr_t kMultiRendererBit = 2u;
    static constexpr uintptr_t kRendererPtrMask = ~uintptr_t(3u);

    void note_renderer_ref(Renderer* r) noexcept {
        if (!r || (sole_renderer_bits_ & kMultiRendererBit)) return;
        const uintptr_t cur = sole_renderer_bits_ & kRendererPtrMask;
        const uintptr_t ptr = reinterpret_cast<uintptr_t>(r);
        if (!cur) sole_renderer_bits_ = (sole_renderer_bits_ & kUiRefBit) | ptr;
        else if (cur != ptr) sole_renderer_bits_ = (sole_renderer_bits_ & kUiRefBit) | kMultiRendererBit;
    }
    void clear_sole_renderer(const Renderer* r) noexcept {
        if ((sole_renderer_bits_ & kMultiRendererBit) == 0 &&
            (sole_renderer_bits_ & kRendererPtrMask) == reinterpret_cast<uintptr_t>(r)) {
            sole_renderer_bits_ &= kUiRefBit;
        }
    }
    void note_ui_ref() noexcept { sole_renderer_bits_ |= kUiRefBit; }
    bool has_ui_ref() const noexcept { return (sole_renderer_bits_ & kUiRefBit) != 0; }
    bool has_multiple_renderers() const noexcept { return (sole_renderer_bits_ & kMultiRendererBit) != 0; }
    Renderer* sole_renderer() const noexcept {
        return has_multiple_renderers() ? nullptr : reinterpret_cast<Renderer*>(sole_renderer_bits_ & kRendererPtrMask);
    }
    uintptr_t sole_renderer_bits_ = 0;

private:
    mutable uint64_t crc_props_version_ = 0;
    mutable const Shader* crc_shader_ = nullptr;
    mutable int32_t crc_shader_id_ = 0;
    mutable int32_t cached_crc_ = 0;
};

struct MaterialPropertyBlock {
    PropertySheet props;
};
// Calls f(texture, ctx) for every texture a live MaterialPropertyBlock holds (bindings/material.cpp; the block
// registry is locked meanwhile, so f must not create or destroy blocks).
void for_each_property_block_texture(void (*f)(Texture*, void*), void* ctx);
// Clears a texture being destroyed from every live MaterialPropertyBlock.
void forget_texture_in_property_blocks(const Texture* t);
void forget_textures_in_property_blocks(const std::vector<const Texture*>& sorted);
// Resolves a managed MaterialPropertyBlock IntPtr handle on the main thread, or null.
MaterialPropertyBlock* property_block(intptr_t p);
// TEST-ONLY (tests/player/scene_lifetime_test.cpp, tests/core/prefs_and_curve_test.cpp):
// MaterialPropertyBlock.CreateImpl / DestroyImpl and registry counts.
MaterialPropertyBlock* create_property_block_for_test();
void destroy_property_block_for_test(MaterialPropertyBlock* b);
size_t property_block_live_count_for_test();
size_t property_block_graveyard_size_for_test();

// Live native textures and materials, to clear references when one goes away.
void forget_texture(Texture* t);

// Managed classes of the render wrappers (UnityEngine.Texture2D, ...), found on first use.
struct RenderClasses {
    Il2CppClass* texture2d = nullptr;
    Il2CppClass* render_texture = nullptr;
    Il2CppClass* mesh = nullptr;
    Il2CppClass* shader = nullptr;
    Il2CppClass* material = nullptr;
    Il2CppClass* sprite = nullptr;
    Il2CppClass* sprite_renderer = nullptr;
    Il2CppClass* mesh_renderer = nullptr;
    Il2CppClass* mesh_filter = nullptr;
    Il2CppClass* canvas = nullptr;
    Il2CppClass* canvas_renderer = nullptr;
    Il2CppClass* canvas_group = nullptr;
    Il2CppClass* sprite_mask = nullptr;
};
const RenderClasses& render_classes();

// Built-in default Texture2D assets (UnityEngine.Texture2D.whiteTexture / blackTexture).
Texture2D* white_texture();
Texture2D* black_texture();

// Cached procedural unit primitive meshes and default material for GameObject.CreatePrimitive.
// PrimitiveType: 0 Sphere, 1 Capsule, 2 Cylinder, 3 Cube, 4 Plane, 5 Quad.
Mesh* primitive_mesh(int primitive_type);
Material* default_primitive_material();
void forget_primitive_mesh(const Mesh* m);
void forget_primitive_material(const Material* m);

// Clears references to a destroyed Material/Mesh across UI and sprite renderers.
void forget_material(Material* m);
void forget_mesh(Mesh* m);

class Sprite;
// While a render forget batch is open, retiring Textures, Materials, Meshes, and Sprites only records them; when the
// last batch closes, every Material, Camera, PropertyBlock, queued draw, CanvasRenderer, UI cache, Sprite, Renderer,
// MeshFilter, Tilemap, and static sprite batch is swept once for all of them instead of once per retired asset.
// Close it before the graveyard is flushed: until then holders may still point at the retired objects.
void begin_render_forget_batch();
void end_render_forget_batch();
bool defer_sprite_forget_in_render_batch(const Sprite* s);
struct RenderForgetBatch {
    explicit RenderForgetBatch(bool on) : on_(on) {
        if (on_) begin_render_forget_batch();
    }
    ~RenderForgetBatch() {
        if (on_) end_render_forget_batch();
    }
    RenderForgetBatch(const RenderForgetBatch&) = delete;
    RenderForgetBatch& operator=(const RenderForgetBatch&) = delete;
private:
    bool on_;
};

}  // namespace radical::render

namespace radical {
inline bool class_is_texture_base(ClassID id) {
    return id == ClassID::Texture2D || id == ClassID::Cubemap ||
           id == ClassID::RenderTexture || id == ClassID::Texture;
}
RADICAL_OBJECT_CAST_PRED(render::Texture, class_is_texture_base);
RADICAL_OBJECT_CAST_CLASS_ID(render::Texture2D, ClassID::Texture2D);
RADICAL_OBJECT_CAST_CLASS_ID(render::Cubemap, ClassID::Cubemap);
RADICAL_OBJECT_CAST_CLASS_ID(render::RenderTexture, ClassID::RenderTexture);
RADICAL_OBJECT_CAST_CLASS_ID(render::Mesh, ClassID::Mesh);
RADICAL_OBJECT_CAST_CLASS_ID(render::Shader, ClassID::Shader);
RADICAL_OBJECT_CAST_CLASS_ID(render::Material, ClassID::Material);
}  // namespace radical
