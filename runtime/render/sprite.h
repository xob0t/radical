// Sprite, Renderer, SpriteRenderer, MeshFilter, MeshRenderer, SpriteMask: native objects,
// serialized loaders, scene-component camera rendering, and SortingLayer helpers.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "core/object.h"
#include "render/geometry_pool.h"
#include "render/matrix.h"
#include "render/objects.h"
#include "render/skinning.h"
#include "gfx/device.h"

namespace radical::render {

namespace detail {
extern std::atomic<uint64_t> g_sprite_bounds_epoch;
extern std::atomic<uint64_t> g_sprite_quiet_slab_gen;
extern std::atomic<uint64_t> g_mesh_quiet_slab_gen;
}  // namespace detail

class Sprite final : public Object {
public:
    Sprite() : Object(ClassID::Sprite, DeferRegister{}) { register_object(); }
    ~Sprite() override;
    void on_retire() override;

    struct SecondaryTexture {
        std::string name;
        Texture2D* texture = nullptr;
        mutable int32_t prop_id = 0;  // lazily cached property_id(name)
    };

    Texture2D* texture = nullptr;
    Texture2D* alpha_texture = nullptr;
    uint32_t bounds_ver = 1;  // bumped whenever local bounds / pivot_norm change
    std::vector<SecondaryTexture> secondary_textures;

    Rect rect{0, 0, 0, 0};            // pixels in texture space
    Vector2 offset{0, 0};             // pixels
    Vector4 border{0, 0, 0, 0};       // left, bottom, right, top in pixels
    float pixels_per_unit = 100.0f;
    Vector2 pivot_norm{0.5f, 0.5f};   // normalized [0, 1] as serialized
    uint32_t extrude = 0;
    bool is_polygon = false;

    Rect texture_rect{0, 0, 0, 0};
    Vector2 texture_rect_offset{0, 0};
    Vector4 uv_transform{0, 0, 0, 0};
    uint32_t settings_raw = 0;
    float downscale_multiplier = 1.0f;

    // Tight sprite mesh (local units relative to pivot) decoded from m_RD.
    // Managed bindings (Sprite.vertices / triangles / uv) and SpriteMask always observe these canonical arrays.
    std::vector<Vector3> positions;
    std::vector<Vector2> uvs;
    std::vector<uint16_t> indices;
    std::vector<std::vector<Vector2>> physics_shapes;
    Vector3 bounds_center{0, 0, 0};
    Vector3 bounds_extents{0, 0, 0};

    // Optional render-only bounding quad built by simplify_tight_mesh() for SpriteRenderer draws and
    // sprite lighting plane checks while keeping canonical positions/uvs/indices untouched.
    struct SimpleQuad {
        Vector3 positions[4];
        Vector2 uvs[4];
        uint16_t indices[6];
    };
    struct MeshView {
        const Vector3* positions = nullptr;
        const Vector2* uvs = nullptr;
        const uint16_t* indices = nullptr;
        uint32_t vertex_count = 0;
        uint32_t index_count = 0;
    };
    std::unique_ptr<SimpleQuad> simplified_quad;

    MeshView draw_mesh() const {
        if (simplified_quad) {
            return {simplified_quad->positions, simplified_quad->uvs, simplified_quad->indices, 4u, 6u};
        }
        return {positions.data(), uvs.data(), indices.data(), uint32_t(positions.size()), uint32_t(indices.size())};
    }

    Vector2 pivot_pixels() const { return {pivot_norm.x * rect.width, pivot_norm.y * rect.height}; }
    bool is_packed() const { return (settings_raw & 1u) != 0; }
    int32_t packing_mode() const { return int32_t((settings_raw >> 1) & 1u); }
    int32_t packing_rotation() const { return int32_t((settings_raw >> 2) & 15u); }

    Vector4 outer_uvs() const;
    Vector4 inner_uvs() const;
    Vector4 padding() const;
    // Maps a local-space mesh position (units relative to pivot) to normalized atlas UVs using
    // uv_transform and packing_rotation() reflected/rotated around texture_rect.
    Vector2 uv_from_local(float px, float py, float tw, float th) const;
    void build_fallback_quad();
    void recompute_bounds();
    // Replaces the sprite's canonical mesh geometry (positions, UVs, indices) from vertices in
    // sprite-rect pixel space [0..rect.width] x [0..rect.height] and triangle indices, matching
    // Unity's Sprite.OverrideGeometry. Invalid inputs leave the existing geometry unchanged.
    bool override_geometry(const Vector2* verts, size_t vcount, const uint16_t* tris, size_t icount);
    // Builds a render-only 4-vertex, 2-triangle bounding quad for complex (> max_verts) unpacked or
    // rect-packed, non-polygon, unrotated, Z==0 planar, uniform-winding, affine-UV tight sprite meshes
    // whose UVs lie inside the effective sprite rectangle. Canonical positions/uvs/indices stay untouched.
    bool simplify_tight_mesh(uint32_t max_verts);
    static uint32_t parse_rect_mesh_over(const char* value);

    // Lazily uploads immutable (pos, uv) + index geometry to the shared static geometry pool
    // so unflipped draw_mode==0 sprites and SpriteMasks draw with zero per-frame staging/ring writes.
    struct GpuGeometry {
        geometry::Span vb;
        geometry::Span ib;
        uint32_t vb_bytes = 0;
        uint32_t ib_bytes = 0;
        const gfx::Device* dev = nullptr;
        uint32_t geo_ver = 1;
        uint32_t finite_count = 0;
        uint8_t finite_state = 0;  // 0 = unchecked, 1 = finite, 2 = non-finite
        bool attempted = false;
    };
    mutable GpuGeometry gpu_geo_;
    // Local XY AABB and Z==0 planarity of positions, populated by recompute_bounds() and keyed by
    // (bounds_ver, vertex_count) so sprite_spot_plane() projects 4 corners on axis-aligned tight meshes.
    struct PlanarBounds {
        uint32_t bounds_ver = 0;
        uint32_t vertex_count = 0;
        bool valid = false;
        bool planar_z0 = false;
        float min_x = 0, max_x = 0, min_y = 0, max_y = 0;
    };
    PlanarBounds planar_bounds_;
    bool ensure_gpu_geometry(gfx::Buffer*& vb_out, uint32_t& vb_off, gfx::Buffer*& ib_out, uint32_t& ib_off) const;
    void release_gpu_geometry() const;
};

class Renderer : public Component {
public:
    ~Renderer() override;
    void on_retire() override;

    struct Lightmap {
        int32_t index = -1;
        Vector4 scale_offset{1, 1, 0, 0};
        bool is_default() const {
            return index == -1 && scale_offset.x == 1 && scale_offset.y == 1 && scale_offset.z == 0 && scale_offset.w == 0;
        }
    };
    // Allocate extra materials, property blocks, custom bounds and lightmap state on demand.
    struct MaterialBlockSlot {
        int32_t index = 0;
        PropertySheet props;
    };
    struct Rare {
        Lightmap baked, realtime;
        std::vector<Material*> extra_shared;
        std::vector<Material*> instanced_materials;
        PropertySheet property_block;
        bool has_global_property_block = false;
        std::vector<MaterialBlockSlot> material_property_blocks;
        Vector3 custom_bounds_center{0, 0, 0};
        Vector3 custom_bounds_extents{0, 0, 0};
        int32_t probe_anchor_id = 0;
    };

    int32_t sorting_layer_id = 0;
    int32_t sorting_order = 0;
    int32_t renderer_priority = 0;
    uint32_t rendering_layer_mask = 1;
    int32_t mask_interaction = 0;     // 0 None, 1 VisibleInsideMask, 2 VisibleOutsideMask
    int32_t shadow_casting_mode = 1;
    bool enabled = true;
    bool force_rendering_off = false;
    bool receive_shadows = true;
    // Visibility (visibility.h): the last frame a camera drew it (0: never), its place in the visible set (-1: out).
    uint32_t seen_frame = 0;
    int32_t visible_slot = -1;
    bool has_property_block = false;
    bool has_custom_bounds = false;
    bool has_primary_shared_ = false;
    bool anim_material_bound = false;  // bound by an Animator Kind::Material curve (fits existing padding)
    Material* primary_shared_material_ = nullptr;
    std::unique_ptr<Rare> rare_;
    // O(1) slot in sprite.cpp's active-renderer layer buckets (-1 when not listed).
    int32_t active_slot = -1;
    // O(1) slot in scene_collect.cpp's per-layer QuietBoundsSlab (owned by ActiveRendererTable::mutex):
    // 0 = not in a slab; > 0 = slab.quiet[slot - 1]; < 0 = slab.dynamic[-1 - slot].
    int32_t quiet_slab_slot = 0;
    int8_t active_layer = -1;
    int8_t light_probe_usage = 1;       // LightProbeUsage.BlendProbes
    int8_t reflection_probe_usage = 1;  // ReflectionProbeUsage.BlendProbes
    int8_t motion_vector_mode = 1;      // MotionVectorGenerationMode.Object

    Lightmap lightmap(bool realtime = false) const {
        if (!rare_) return {};
        return realtime ? rare_->realtime : rare_->baked;
    }
    void set_lightmap(Lightmap map, bool realtime = false);

    size_t shared_material_count() const;
    size_t material_count() const;
    Material* active_material(size_t index = 0) const;
    // Inline fast path for the common material slot 0 (no Rare block -> single pointer check).
    Material* active_material_0() const {
        if (!rare_) {
            Material* m = has_primary_shared_ ? primary_shared_material_ : nullptr;
            return (m && !m->is_destroyed()) ? m : nullptr;
        }
        return active_material(0);
    }
    Material* shared_material(size_t index = 0) const;
    Material* get_or_clone_material(size_t index = 0);
    void push_shared_material(Material* m);
    void set_shared_material(size_t index, Material* m);
    void set_material(size_t index, Material* m);
    void set_shared_materials(Material* const* mats, size_t count);
    void set_shared_materials(const std::vector<Material*>& mats) { set_shared_materials(mats.data(), mats.size()); }
    void clear_materials();
    void forget_material(const Material* m);
    void forget_materials(const std::vector<const Material*>& sorted);

    const PropertySheet* property_block_if_any() const {
        return (has_property_block && rare_ && rare_->has_global_property_block && !rare_->property_block.empty())
                   ? &rare_->property_block
                   : nullptr;
    }
    const PropertySheet* global_property_block() const {
        return (has_property_block && rare_ && rare_->has_global_property_block) ? &rare_->property_block : nullptr;
    }
    const PropertySheet* property_block_for_material(int32_t mat_index) const {
        if (!has_property_block || !rare_ || mat_index < 0) return nullptr;
        for (const auto& slot : rare_->material_property_blocks)
            if (slot.index == mat_index) return &slot.props;
        return nullptr;
    }
    bool has_nonempty_material_property_blocks() const {
        if (!has_property_block || !rare_) return false;
        for (const auto& slot : rare_->material_property_blocks)
            if (!slot.props.empty()) return true;
        return false;
    }
    template <typename F>
    void for_each_property_block(F&& f) const {
        if (!has_property_block || !rare_) return;
        if (rare_->has_global_property_block && !rare_->property_block.empty()) f(rare_->property_block);
        for (const auto& slot : rare_->material_property_blocks)
            if (!slot.props.empty()) f(slot.props);
    }
    PropertySheet& edit_property_block(bool from_animator = false);
    PropertySheet& edit_property_block_for_material(int32_t mat_index);
    void clear_property_block();
    void clear_property_block_for_material(int32_t mat_index);
    void forget_property_block_texture(const Texture* t);
    void forget_property_block_textures(const std::vector<const Texture*>& sorted);

    void set_custom_bounds(Vector3 center, Vector3 extents);
    void reset_custom_bounds();
    bool get_custom_bounds(Vector3& center, Vector3& extents) const;
    void copy_rare_from(const Renderer& src);
    void add_renderer_memory(HeapBytes& h) const;

    virtual void compute_local_bounds(Vector3& center, Vector3& extents) const;
    // Maps the renderer's geometry to world space. Null means already in world space.
    Transform* render_transform() const;
    virtual void compute_world_bounds(Vector3& center, Vector3& extents) const;

protected:
    Renderer(ClassID id, DeferRegister);
    Rare& ensure_rare();

private:
    bool references_material(const Material* m) const;
    void maybe_clear_sole_renderer(Material* prev);
};

class SpriteRenderer final : public Renderer {
public:
    SpriteRenderer();
    ~SpriteRenderer() override;
    void on_retire() override;

    Sprite* sprite = nullptr;
    Color color{1, 1, 1, 1};
    bool flip_x = false;
    bool flip_y = false;
    int32_t draw_mode = 0;  // 0 Simple, 1 Sliced, 2 Tiled
    Vector2 size{1, 1};
    float adaptive_mode_threshold = 0.5f;
    int32_t tile_mode = 0;          // 0 Continuous, 1 Adaptive
    int32_t sprite_sort_point = 0;  // 0 Center, 1 Pivot

    // Cached world AABB, pivot world position, and sorting-layer order invalidated on Transform world_ver,
    // sprite/local bounds, or sorting layer change. Hot hit-check + AABB fields sit first for L1D locality.
    struct CullCache {
        const Transform* transform = nullptr;
        const Sprite* sprite = nullptr;
        uint64_t graveyard_epoch = 0;
        uint64_t sprite_bounds_epoch = 0;
        uint64_t validated_pass_stamp = 0;  // shared cache epoch and camera pass
        uint32_t quiet_tgen = 0;            // quiet_transform_generation() when stationary
        uint32_t world_ver = 0;
        uint32_t transform_creation = 0;
        uint32_t sprite_creation = 0;
        uint32_t sprite_bounds_ver = 0;
        Vector3 wc{0, 0, 0};
        Vector3 we{0, 0, 0};
        Vector3 pivot_wp{0, 0, 0};
        int32_t draw_mode = -1;
        int32_t sl_id = 0;
        uint32_t sl_gen = 0;
        int32_t sl_order = 0;
        bool has_extents = false;
        uint8_t flip_bits = 0;
        uint8_t quiet_streak = 0;
        uint8_t quiet_slab_flags = 0;  // bit 0: in_quiet_slab, bit 1: quiet_slab_banned
        uint16_t quiet_last_frame = 0;
        static constexpr uint8_t kInQuietSlab = 1u << 0;
        static constexpr uint8_t kQuietSlabBanned = 1u << 1;
        bool in_quiet_slab() const noexcept { return (quiet_slab_flags & kInQuietSlab) != 0; }
        bool quiet_slab_banned() const noexcept { return (quiet_slab_flags & kQuietSlabBanned) != 0; }
        void set_in_quiet_slab(bool on) noexcept {
            if (on) quiet_slab_flags |= kInQuietSlab;
            else quiet_slab_flags &= uint8_t(~kInQuietSlab);
        }
        void set_quiet_slab_banned() noexcept { quiet_slab_flags |= kQuietSlabBanned; }
        // Cold fields touched only on cache miss or Sliced/Tiled mode.
        Vector2 cached_size{0, 0};
        Vector3 lc{0, 0, 0};
        Vector3 le{0, 0, 0};
    };
    mutable CullCache cull_cache;

    void note_bounds_changed() const noexcept {
        cull_cache.quiet_tgen = 0;
        cull_cache.quiet_streak = 0;
        if (cull_cache.sprite != nullptr || cull_cache.in_quiet_slab()) {
            cull_cache.set_quiet_slab_banned();
        }
        if (cull_cache.in_quiet_slab()) {
            cull_cache.set_in_quiet_slab(false);
            detail::g_sprite_quiet_slab_gen.fetch_add(1, std::memory_order_release);
        }
    }
    void set_sprite(Sprite* next) noexcept {
        if (sprite != next) {
            sprite = next;
            note_bounds_changed();
        }
    }
    void set_flip_x(bool v) noexcept {
        if (flip_x != v) {
            flip_x = v;
            note_bounds_changed();
        }
    }
    void set_flip_y(bool v) noexcept {
        if (flip_y != v) {
            flip_y = v;
            note_bounds_changed();
        }
    }
    void set_draw_mode(int32_t v) noexcept {
        if (draw_mode != v) {
            draw_mode = v;
            note_bounds_changed();
        }
    }
    void set_size(Vector2 v) noexcept {
        if (size.x != v.x || size.y != v.y) {
            size = v;
            if (draw_mode != 0) note_bounds_changed();
        }
    }

    void compute_local_bounds(Vector3& center, Vector3& extents) const override;
};

class MeshFilter final : public Component {
public:
    // Zero-overhead Mesh* slot that bumps mesh_cull_epoch() on pointer changes ONLY once a
    // MeshRenderer::CullCache has cached this MeshFilter (`watched == true`), so spawning new
    // MeshFilters/shards never invalidates static level MeshRenderer caches.
    struct MeshSlot {
        Mesh* ptr = nullptr;
        mutable bool watched = false;
        MeshSlot() = default;
        MeshSlot(Mesh* p) : ptr(p) {}
        MeshSlot(const MeshSlot& o) noexcept : ptr(o.ptr), watched(false) {}
        MeshSlot& operator=(Mesh* p) {
            if (ptr != p) {
                ptr = p;
                if (watched) bump_mesh_cull_epoch();
            }
            return *this;
        }
        MeshSlot& operator=(const MeshSlot& o) { return (*this = o.ptr); }
        operator Mesh*() const noexcept { return ptr; }
        Mesh* operator->() const noexcept { return ptr; }
        explicit operator bool() const noexcept { return ptr != nullptr; }
    };

    MeshFilter() : Component(ClassID::MeshFilter, DeferRegister{}) { register_object(); }
    ~MeshFilter() override;
    void on_retire() override;

    MeshSlot shared_mesh;
    MeshSlot instanced_mesh;
    void watch_cull() const noexcept {
        shared_mesh.watched = true;
        instanced_mesh.watched = true;
    }

    Mesh* active_mesh() const;
};

class MeshRenderer final : public Renderer {
public:
    MeshRenderer() : Renderer(ClassID::MeshRenderer, DeferRegister{}) { register_object(); }
    ~MeshRenderer() override { begin_destroy(); }

    // A zero count denotes an ordinary renderer, even when a root is present.
    uint16_t first_submesh = 0;
    uint16_t batch_count = 0;
    int32_t batch_root_id = 0;
    int32_t additional_vertex_streams_id = 0;
    int32_t enlighten_vertex_stream_id = 0;

    // Per-renderer MeshFilter and static/dynamic world AABB cache (sprite.cpp / scene_collect.cpp):
    // hot hit-check + world AABB fields sit first in one 64B cache line so off-screen static-batched
    // meshes cull with zero pointer chases to GameObject, MeshFilter, Mesh, Transform, or tcache.
    struct CullCache {
        uint64_t graveyard_epoch = 0;
        uint64_t mesh_cull_epoch = 0;
        uint64_t validated_pass_stamp = 0;  // shared cache epoch and camera pass
        Vector3 wc{0, 0, 0};
        Vector3 we{0, 0, 0};
        uint32_t quiet_tgen = 0;            // quiet_transform_generation() when stationary
        uint16_t cached_first_submesh = 0;
        uint16_t cached_batch_count = 0;
        bool valid = false;
        bool has_bounds = false;
        bool has_extents = false;
        bool tf_is_null = false;
        bool mesh_is_dynamic = false;
        uint8_t quiet_streak = 0;
        uint16_t quiet_last_frame = 0;
        // Cold fields: only touched on dynamic transforms, cache misses, or visible renderers.
        const Transform* render_tf = nullptr;
        const Mesh* mesh = nullptr;
        const MeshFilter* mesh_filter = nullptr;
        uint64_t mf_gy_epoch = 0;
        uint64_t mf_class_gen = 0;
        uint64_t mesh_rev = 0;
        uint32_t mf_creation = 0;
        uint32_t mf_comp_count = 0;
        uint32_t tf_creation = 0;
        uint32_t mesh_creation = 0;
        uint32_t world_ver = 0;
        int32_t cached_batch_root_id = 0;
        int32_t sl_id = 0;
        uint32_t sl_gen = 0;
        int32_t sl_order = 0;
        bool has_local = false;
        bool in_quiet_slab = false;
        Vector3 lc{0, 0, 0};
        Vector3 le{0, 0, 0};
    };
    mutable CullCache cull_cache;

    void note_bounds_changed() const noexcept {
        cull_cache.quiet_tgen = 0;
        cull_cache.quiet_streak = 0;
        if (cull_cache.in_quiet_slab) {
            cull_cache.in_quiet_slab = false;
            detail::g_mesh_quiet_slab_gen.fetch_add(1, std::memory_order_release);
        }
    }

    const MeshFilter* cached_mesh_filter() const;
    Mesh* active_mesh() const;
    bool mesh_bounds(Vector3& center, Vector3& extents) const;
    void compute_local_bounds(Vector3& center, Vector3& extents) const override;
    void set_static_batch_info(int32_t first_submesh_in, int32_t submesh_count_in);
};

// Monotonic counter bumped whenever static-batch metadata becomes active on a MeshRenderer
// (e.g. Renderer.SetStaticBatchInfo during OnPreRender/visibility callbacks), so draw_scene_list
// never misses a newly static-batched mesh on a stale cull-time hint.
void note_static_batch_changed();
uint64_t static_batch_change_generation();

// Store instance IDs so a destroyed bone leaves a null slot without shifting vertex bone indices.
class SkinnedMeshRenderer final : public Renderer {
public:
    // Vector of bone instance IDs with a lazily cached FNV-1a hash invalidated automatically on
    // any mutating access, avoiding per-draw O(bones) re-hashing on pose-cache hits.
    class BoneIdList {
    public:
        using value_type = int32_t;
        using iterator = std::vector<int32_t>::iterator;
        using const_iterator = std::vector<int32_t>::const_iterator;

        BoneIdList() = default;
        BoneIdList(std::initializer_list<int32_t> init) : ids_(init) {}
        BoneIdList& operator=(std::initializer_list<int32_t> init) {
            ids_ = init;
            hash_valid_ = false;
            return *this;
        }
        BoneIdList& operator=(const std::vector<int32_t>& v) {
            ids_ = v;
            hash_valid_ = false;
            return *this;
        }

        size_t size() const noexcept { return ids_.size(); }
        bool empty() const noexcept { return ids_.empty(); }
        size_t capacity() const noexcept { return ids_.capacity(); }
        const int32_t* data() const noexcept { return ids_.data(); }
        int32_t* data() noexcept {
            hash_valid_ = false;
            return ids_.data();
        }
        const int32_t& operator[](size_t i) const noexcept { return ids_[i]; }
        int32_t& operator[](size_t i) noexcept {
            hash_valid_ = false;
            return ids_[i];
        }
        const_iterator begin() const noexcept { return ids_.begin(); }
        const_iterator end() const noexcept { return ids_.end(); }
        const_iterator cbegin() const noexcept { return ids_.cbegin(); }
        const_iterator cend() const noexcept { return ids_.cend(); }
        iterator begin() noexcept {
            hash_valid_ = false;
            return ids_.begin();
        }
        iterator end() noexcept {
            hash_valid_ = false;
            return ids_.end();
        }
        void clear() noexcept {
            ids_.clear();
            hash_valid_ = false;
        }
        void reserve(size_t n) { ids_.reserve(n); }
        void resize(size_t n, int32_t val = 0) {
            ids_.resize(n, val);
            hash_valid_ = false;
        }
        void push_back(int32_t id) {
            ids_.push_back(id);
            hash_valid_ = false;
        }
        bool hash_cached_for_test() const noexcept { return hash_valid_; }
        operator const std::vector<int32_t>&() const noexcept { return ids_; }

        uint64_t hash() const noexcept {
            if (!hash_valid_) {
                uint64_t h = 14695981039346656037ull;
                for (int32_t id : ids_) {
                    h ^= uint64_t(uint32_t(id));
                    h *= 1099511628211ull;
                }
                cached_hash_ = h;
                hash_valid_ = true;
            }
            return cached_hash_;
        }

    private:
        std::vector<int32_t> ids_;
        mutable uint64_t cached_hash_ = 0;
        mutable bool hash_valid_ = false;
    };

    SkinnedMeshRenderer() : Renderer(ClassID::SkinnedMeshRenderer, DeferRegister{}) { register_object(); }
    ~SkinnedMeshRenderer() override;
    void on_retire() override;

    int32_t mesh_id = 0;
    int32_t root_bone_id = 0;
    BoneIdList bone_ids;
    bool update_when_offscreen = false;
    int32_t quality = 0;  // SkinQuality.Auto

    uint64_t bone_ids_hash() const noexcept { return bone_ids.hash(); }

    Mesh* active_mesh() const;
    void compute_local_bounds(Vector3& center, Vector3& extents) const override;
    void compute_world_bounds(Vector3& center, Vector3& extents) const override;
    void compute_world_bounds(Vector3& center, Vector3& extents, detail::TransformWorldCache* tcache) const;
    bool has_active_dynamic_world_bounds() const noexcept;
    void release_skin_cache() const;

    struct SkinStreamCache {
        uint64_t preskin_pass = 0;
        const gfx::Device* dev = nullptr;
        const Mesh* mesh = nullptr;
        uint64_t mesh_rev = 0;
        int frame = -1;
        uint64_t transform_gen = 0;
        uint64_t ring_epoch = 0;
        size_t bone_count = 0;
        uint64_t bone_hash = 0;
        Matrix4 world = Matrix4::identity();
        gfx::VertexStream stream{};

        // Cross-frame local-space bone pose cache and bounded persistent GPU VB
        // (budget/eviction managed by SkinnedVBCache in sprite.cpp).
        SkinBonePoses poses;
        SkinBoneWorldStamp world_stamp;
        bool has_poses = false;
        std::unique_ptr<gfx::Buffer> persistent_buf;
        size_t persistent_bytes = 0;
        uint32_t persistent_stride = 0;
        int persistent_last_frame = -1;
        uint8_t consecutive_changes = 0;
        int32_t cache_slot = -1;

        // Cached GPU-skinning 3x4 bone palette populated in parallel by preskin_visible_skinned_meshes.
        const Mesh* gpu_palette_mesh = nullptr;
        uint64_t gpu_palette_mesh_rev = 0;
        size_t gpu_palette_bone_count = 0;
        uint64_t gpu_palette_bone_hash = 0;
        uint64_t gpu_palette_tgen = 0;
        Matrix4 gpu_palette_world = Matrix4::identity();
        SkinBoneWorldStamp gpu_palette_stamp;
        std::vector<Vector4> gpu_palette_rows;
        bool gpu_palette_needs_scaled = false;
        bool gpu_palette_valid = false;
    };
    mutable SkinStreamCache skin_cache_;

    // Per-renderer cull cache (scene_collect.cpp): caches resolved root bone / mesh pointers
    // (guarded by graveyard_epoch) and world AABB across same-frame cameras and steady frames.
    struct CullCache {
        uint64_t graveyard_epoch = 0;
        uint64_t tgen = 0;
        uint64_t ui_tgen = 0;
        uint64_t tf_class_gen = 0;
        uint64_t rt_class_gen = 0;
        uint64_t bone_bounds_epoch = 0;
        uint64_t mesh_rev = 0;
        uint64_t bone_hash = 0;
        int64_t bounds_stamp = 0;
        Vector3 wc{0, 0, 0};
        Vector3 we{0, 0, 0};
        const Transform* root_tf = nullptr;
        const Transform* render_tf = nullptr;
        const Mesh* mesh = nullptr;
        size_t bone_count = 0;
        int frame = -1;
        uint32_t tf_creation = 0;
        uint32_t mesh_creation = 0;
        uint32_t world_ver = 0;
        int32_t cached_root_bone_id = 0;
        int32_t cached_mesh_id = 0;
        int32_t sl_id = 0;
        uint32_t sl_gen = 0;
        int32_t sl_order = 0;
        bool valid = false;
        bool was_offscreen = false;
        bool has_extents = false;
        bool has_custom_bounds = false;
        Vector3 lc{0, 0, 0};
        Vector3 le{0, 0, 0};
    };
    mutable CullCache cull_cache;

private:
    mutable int dynamic_world_frame_ = -1;
    mutable uint64_t dynamic_root_version_ = 0;
    mutable Vector3 dynamic_center_{}, dynamic_extents_{};
};

// UnityEngine.U2D.SpriteShapeRenderer: draws the geometry a SpriteShapeController writes into its buffers through the
// SpriteShapeModule's API (GetSegments / GetChannels / GetBounds wrap these arrays as NativeArrays;
// bindings/sprite.cpp). The vertices are one array per channel. As in Unity, each segment's vertices and indices
// follow the earlier segments', and its indices count from its own first vertex (the sum of the earlier
// vertexCounts). Segment 0 is the fill (material 0, the fill texture from Prepare); the others are edges and corners
// (material 1 when there is one, the texture of sprites[spriteIndex]). The colour tints every vertex.
class SpriteShapeRenderer final : public Renderer {
public:
    SpriteShapeRenderer() : Renderer(ClassID::SpriteShapeRenderer, DeferRegister{}) { register_object(); }
    ~SpriteShapeRenderer() override;
    void on_retire() override;

    struct Segment {  // UnityEngine.U2D.SpriteShapeSegment
        int32_t geom_index = 0, index_count = 0, vertex_count = 0, sprite_index = -1;
    };
    static_assert(sizeof(Segment) == 16, "SpriteShapeSegment is 16 bytes");

    Color color{1, 1, 1, 1};
    std::vector<uint16_t> indices;
    std::vector<Vector3> positions;
    std::vector<Vector2> uv0;
    std::vector<Vector3> normals;
    std::vector<Vector4> tangents;
    struct Rgba8 {  // UnityEngine.Color32
        uint8_t r = 255, g = 255, b = 255, a = 255;
    };
    std::vector<Rgba8> colors;  // used when the controller asks for the colour channel
    bool has_colors = false;
    std::vector<Segment> segments;
    Texture2D* fill_texture = nullptr;
    std::vector<Sprite*> sprites;
    Vector3 bounds[2] = {{0, 0, 0}, {0, 0, 0}};  // unified local bounds (SetLocalAABB and GetBounds())
    bool has_bounds = false;                     // true once SetLocalAABB or GetBounds() has been called
    uint32_t shader_user_value = 0;

    // Set by Prepare once the controller commits its generated mesh buffers; cleared whenever geometry
    // channels or segments are resized or fetched for writing. Only prepared shapes upload to the static
    // geometry pool so raw-pointer edits without Prepare stay live.
    bool prepared = false;

    // Lazily uploads validated, interleaved vertex + index geometry to the shared static geometry pool
    // so static SpriteShapes draw without per-frame index scans, color staging, or transient ring copies.
    struct CachedSegment {
        uint32_t vb_byte_offset = 0;  // 16-byte aligned byte offset from gpu_geo_.vb start
        uint32_t first_index = 0;     // uint16_t element offset from gpu_geo_.ib start
        uint32_t index_count = 0;
        int32_t geom_index = 0;
        int32_t sprite_index = -1;
    };
    struct GpuGeometry {
        geometry::Span vb;
        geometry::Span ib;
        uint32_t vb_bytes = 0;
        uint32_t ib_bytes = 0;
        const gfx::Device* dev = nullptr;
        std::vector<CachedSegment> segments;
        Color baked_color{1, 1, 1, 1};
        bool has_colors = false;
        bool ready = false;
        bool attempted = false;
    };
    mutable GpuGeometry gpu_geo_;

    // SetMeshDataCount / SetMeshChannelInfo: room for the vertices and indices, the channels in `channel_mask`
    // (1 << VertexAttribute) beyond position, uv0 and the indices.
    void set_mesh_data_count(int vertex_count, int index_count, uint32_t channel_mask);
    void invalidate_gpu_geometry();
    void release_gpu_geometry() const;
    bool ensure_gpu_geometry(gfx::Buffer*& vb_out, uint32_t& vb_off, gfx::Buffer*& ib_out, uint32_t& ib_off) const;
    void compute_local_bounds(Vector3& center, Vector3& extents) const override;
};

class SpriteMask final : public Renderer {
public:
    SpriteMask() : Renderer(ClassID::SpriteMask, DeferRegister{}) { register_object(); }
    ~SpriteMask() override { begin_destroy(); }

    Sprite* sprite = nullptr;
    float alpha_cutoff = 0.2f;
    int32_t front_sorting_layer_id = 0;
    int32_t front_sorting_order = 0;
    int32_t back_sorting_layer_id = 0;
    int32_t back_sorting_order = 0;
    bool is_custom_range_active = false;
    int32_t sprite_sort_point = 0;
    int32_t mask_source = 0;

    void compute_local_bounds(Vector3& center, Vector3& extents) const override;
};

// UnityEngine.Rendering.SortingGroup (ClassID 210): groups descendant renderers into an atomic sorting unit
// ordered at the group's (sortingLayerID, sortingOrder, world-position distance) while sorting children internally.
class SortingGroup final : public Behaviour {
public:
    SortingGroup();
    ~SortingGroup() override;
    void on_retire() override;

    int32_t sorting_layer_id = 0;
    int32_t sorting_order = 0;
    bool sort_at_root = false;
    bool sort_3d_as_2d = false;
    // 0-based slot in the global SortingGroup index table (-1 once retired).
    int32_t group_index = -1;

    int32_t sorting_group_id() const noexcept { return group_index >= 0 ? (group_index + 1) : 0; }
};

// SortingGroup lookup and active-group enumeration (implemented in render/sprite.cpp).
SortingGroup* sorting_group_by_index(int32_t index);
// Nearest active+enabled SortingGroup at or above `go` (skipping `skip` if non-null), or nullptr.
SortingGroup* find_enclosing_sorting_group(const GameObject* go, const Object* skip = nullptr);
// O(1) lock-free check used by SceneCull so scenes without SortingGroups pay zero overhead.
bool has_live_sorting_groups() noexcept;
// Collects all active+enabled non-persistent scene SortingGroups into `out`.
void collect_active_sorting_groups(std::vector<SortingGroup*>& out);

// SpriteMask stencil rules (render_camera_scene_components): the stencil's top four bits are SpriteMask's
// (kSpriteMaskBits; uGUI's Mask keeps the low four). Masks with the same sorting range in the same SortingGroup
// share a range entry. Cameras with at most 4 distinct visible ranges take the static fast path: each range gets
// one fixed bit (0x80, 0x40, 0x20, 0x10) drawn once before the scene list. Cameras with more than 4 distinct
// visible ranges use a dynamic 4-bit LRU slot cache (SpriteMaskBitCache) during scene drawing, clearing and
// redrawing evicted bits on demand (or unioning 5+ overlapping ranges for one renderer into a single bit).
// A renderer with a mask interaction tests the ranges of its own SortingGroup (0: none) that hold its sorting key
// (back < key <= front, Unity's documented range). A heuristic matching observed behaviour, not documented: the
// back bound also holds a renderer that shares its GameObject with one of the range's masks (a shipped game's drop
// shadow, VisibleOutsideMask beside a mask of the same sprite at its back bound, never shows). The likely real rule
// is draw order: a mask's stencil draws are entries in the sorted queue, so a renderer that ties with them on every
// sort key and sorts after them is inside.
constexpr uint8_t kSpriteMaskBits = 0xf0;
struct SpriteMaskRange {
    int64_t back = INT64_MIN, front = INT64_MAX;  // sorting keys: (layer order << 32) + order; no custom range: all
    int32_t group = 0;                            // the nearest SortingGroup's instance id, 0 for none
    uint8_t bit = 0;                              // static bit on the <= 4 fast path (0x80..0x10), 0 past the 4th
    std::vector<int32_t> owners;                  // the GameObjects (instance ids) of the range's masks
};
// Registers (or finds) the range (back, front] in `group` in `ranges` (unlimited count), adds `owner` (the mask's
// GameObject, 0: none) to its owners, and returns its 0-based index in `ranges`. The first four ranges receive static
// bits 0x80, 0x40, 0x20, 0x10 for the <= 4 fast path; ranges past the fourth have bit == 0 and are materialized on
// demand by SpriteMaskBitCache.
uint32_t sprite_mask_range_add(std::vector<SpriteMaskRange>& ranges, int64_t back, int64_t front, int32_t group,
                               int32_t owner = 0);
// Static-path helper: registers (back, front] in `group` (up to 4 ranges) and returns its static bit, or 0 once all
// four static bits are taken.
uint8_t sprite_mask_range_bit(std::vector<SpriteMaskRange>& ranges, int64_t back, int64_t front, int32_t group,
                              int32_t owner = 0);
// Collects into `out` (in sorted ascending order) the indices into `ranges` that hold `key` in `group` (back < key
// <= front, or key == back when `game_object` is one of the range's owners). Pure read-only.
void sprite_mask_active_ranges(int64_t key, int32_t group, const std::vector<SpriteMaskRange>& ranges,
                               std::vector<uint32_t>& out, int32_t game_object = 0);
// Builds the stencil test for `interaction` (1 VisibleInsideMask, 2 VisibleOutsideMask) against the resolved stencil
// bitmask `bits` (subset of kSpriteMaskBits): returns false when the renderer can't show (inside, and `bits == 0`),
// otherwise true with `out` left disabled when it shows untested.
bool sprite_mask_stencil_for_bits(int32_t interaction, uint8_t bits, gfx::StencilState* out);
// The static-path stencil test for `interaction` (1 VisibleInsideMask, 2 VisibleOutsideMask) at `key` in `group`, for
// a renderer on `game_object` (instance id, 0: none): false when the renderer can't show (inside, and no range holds
// it); `out` left disabled when it shows without a test.
bool sprite_mask_stencil(int32_t interaction, int64_t key, int32_t group, const std::vector<SpriteMaskRange>& ranges,
                         gfx::StencilState* out, int32_t game_object = 0);

// Dynamic 4-bit LRU stencil slot cache for cameras with > 4 distinct SpriteMask sorting ranges.
// Manages only the four bits in kSpriteMaskBits (0x80, 0x40, 0x20, 0x10), preserving the low four bits for uGUI Mask.
struct SpriteMaskBitCache {
    struct Slot {
        uint8_t bit = 0;
        std::vector<uint32_t> ranges;  // sorted range indices currently OR'd into `bit`; empty => known 0 everywhere
        uint64_t last_use = 0;
        bool poisoned = false;  // set when clearing this bit failed; never reused until reset()
    };

    Slot slots[4] = {{0x80, {}, 0, false}, {0x40, {}, 0, false}, {0x20, {}, 0, false}, {0x10, {}, 0, false}};
    uint64_t clock = 0;

    void reset() {
        static constexpr uint8_t kBits[4] = {0x80, 0x40, 0x20, 0x10};
        for (int i = 0; i < 4; ++i) {
            slots[i].bit = kBits[i];
            slots[i].ranges.clear();
            slots[i].last_use = 0;
            slots[i].poisoned = false;
        }
        clock = 0;
    }

    void poison_bit(uint8_t bit) {
        for (int s = 0; s < 4; ++s) {
            if (slots[s].bit == bit) {
                slots[s].poisoned = true;
                slots[s].ranges.clear();
            }
        }
    }

    // Materializes all sorted, unique range indices in `active` into a subset of the four SpriteMask stencil bits and
    // returns their bitwise OR (0 if `active` is empty or all slots are poisoned and clearing failed).
    // - `clear_slot_fn(uint8_t bit, const std::vector<uint32_t>& old_ranges) -> bool` zeroes ONLY `bit` before reusing
    //   a non-empty slot and returns true ONLY when `bit` is guaranteed cleared. Returning false poisons that slot so
    //   stale stencil contents are never reused during this camera pass.
    // - `draw_range_fn(uint32_t range_idx, uint8_t bit)` ORs every visible mask of `range_idx` into `bit`.
    template <class ClearFn, class DrawFn>
    uint8_t materialize(const std::vector<uint32_t>& active, ClearFn&& clear_slot_fn, DrawFn&& draw_range_fn) {
        if (active.empty()) return 0;

        // 1. Exact slot hit (single range or previously built union of the exact same active set).
        for (int s = 0; s < 4; ++s) {
            if (!slots[s].poisoned && slots[s].ranges == active) {
                slots[s].last_use = ++clock;
                return slots[s].bit;
            }
        }

        auto pick_victim = [&](const bool pinned[4]) -> int {
            int victim = -1;
            for (int s = 0; s < 4; ++s) {
                if (pinned[s] || slots[s].poisoned) continue;
                if (slots[s].ranges.empty()) return s;
                if (victim < 0 || slots[s].last_use < slots[victim].last_use) victim = s;
            }
            return victim;
        };

        auto acquire_clean_slot = [&](const bool pinned[4]) -> int {
            for (;;) {
                const int v = pick_victim(pinned);
                if (v < 0) return -1;
                if (slots[v].ranges.empty()) return v;
                if (clear_slot_fn(slots[v].bit, slots[v].ranges)) {
                    slots[v].ranges.clear();
                    return v;
                }
                // Clear failed: poison this bit permanently for the rest of this camera pass so stale pixels
                // cannot contaminate any other range, and retry with another non-poisoned slot.
                slots[v].poisoned = true;
                slots[v].ranges.clear();
            }
        };

        size_t clean_slots = 0;
        for (int s = 0; s < 4; ++s)
            if (!slots[s].poisoned) ++clean_slots;
        if (clean_slots == 0) return 0;

        // 2. 1..4 active ranges (when enough non-poisoned slots exist): pin existing single-range slots, populate
        //    missing ones into empty/LRU unpinned clean slots. If clearing fails mid-way leaving too few clean slots,
        //    fall through to step 3 to union `active` into a remaining clean slot (or fail closed if none remain).
        if (active.size() <= clean_slots) {
            bool pinned[4] = {false, false, false, false};
            int slot_for[4] = {-1, -1, -1, -1};
            const size_t n = active.size();
            for (size_t k = 0; k < n; ++k) {
                for (int s = 0; s < 4; ++s) {
                    if (!slots[s].poisoned && slots[s].ranges.size() == 1 && slots[s].ranges[0] == active[k]) {
                        pinned[s] = true;
                        slot_for[k] = s;
                        break;
                    }
                }
            }
            bool all_allocated = true;
            for (size_t k = 0; k < n; ++k) {
                if (slot_for[k] >= 0) continue;
                const int v = acquire_clean_slot(pinned);
                if (v < 0) {
                    all_allocated = false;
                    break;
                }
                draw_range_fn(active[k], slots[v].bit);
                slots[v].ranges.push_back(active[k]);
                pinned[v] = true;
                slot_for[k] = v;
            }
            if (all_allocated) {
                uint8_t bits = 0;
                const uint64_t use = ++clock;
                for (size_t k = 0; k < n; ++k) {
                    const int s = slot_for[k];
                    slots[s].last_use = use;
                    bits |= slots[s].bit;
                }
                return bits;
            }
        }

        // 3. 5+ simultaneously overlapping ranges (or > clean_slots after poisoning): union all into one clean slot.
        const bool none_pinned[4] = {false, false, false, false};
        const int v = acquire_clean_slot(none_pinned);
        if (v < 0) return 0;  // fail closed: all 4 slots poisoned
        for (uint32_t idx : active) draw_range_fn(idx, slots[v].bit);
        slots[v].ranges = active;
        slots[v].last_use = ++clock;
        return slots[v].bit;
    }
};

// Copies the fields every Renderer has (AddComponent and Instantiate copies).
void copy_renderer_fields(const Renderer* src, Renderer* dst);
// Synchronizes `r`'s membership in its ActiveRendererTable (called on enabled / force_rendering_off changes).
void sync_active_renderer(Renderer* r);

// Default sprite material (Sprites/Default).
Material* default_sprite_material();

// Renders all active SpriteRenderers, MeshRenderers, and ScreenSpaceCamera/WorldSpace Canvases
// visible to `cam` in Unity sorting order (sorting layer -> sorting order -> render queue -> depth).
// `after_cull`, if given, runs once the camera's cull is over and before anything is drawn (render_frame: OnPreRender,
// the target, the clear, the queued draws); false stops the camera (it went in a script). It runs on every path,
// whether or not the camera culls anything in.
void render_camera_scene_components(Camera* cam, int64_t particle_bounds_stamp = -1,
                                    const std::function<bool()>* after_cull = nullptr,
                                    const bool* need_prepass = nullptr);

// The mesh of a sprite drawn in Tiled mode at `target_size` (local units, around the pivot): the borders keep their
// size, the edges and middle repeat (Continuous) or stretch whole tiles (Adaptive, past `threshold`).
void build_tiled_mesh(const Sprite* sp, const Vector2& target_size, bool adaptive, float threshold,
                      std::vector<Vector3>& pos, std::vector<Vector2>& uv, std::vector<uint16_t>& idx);

// CPU-transform dynamic batching helpers for consecutive plain SpriteRenderers sharing material, textures, and
// unmasked stencil state under finite affine transforms. High-vertex sprites above kMaxSpriteBatchVertices stay on
// the cached geometry_pool VB/IB path where zero per-frame vertex upload beats CPU transform + transient ring copies.
inline constexpr size_t kMaxSpriteBatchVertices = 64;
struct SpriteBatchKey {
    Material* mat = nullptr;
    Texture* main_tex = nullptr;
    Texture* alpha_tex = nullptr;
    bool ok = false;
};
bool sprite_extended_batch_enabled();
void set_sprite_extended_batch_for_test(int mode);  // -1: env default, 0: off, 1: on
bool sprite_static_batch_enabled();
void set_sprite_static_batch_for_test(int mode);  // -1: env default, 0: off, 1: on
void clear_static_sprite_batches();
SpriteBatchKey sprite_batch_key(const SpriteRenderer* sr, const Matrix4& world);
bool append_sprite_to_batch(const SpriteRenderer* sr, const Matrix4& world, std::vector<Vector3>& out_pos,
                            std::vector<Vector2>& out_uv, std::vector<Color>& out_col, std::vector<uint16_t>& out_idx,
                            const uint8_t order[3] = nullptr);

// Reference cleanup hooks called when a Texture, Material, Mesh, or Sprite is retired.
void forget_texture_in_sprites(const Texture* t);
void forget_material_in_sprites(const Material* m);
void forget_mesh_in_sprites(const Mesh* m);
void forget_sprite_in_renderers(const Sprite* s);
void forget_assets_in_sprites(const std::vector<const Texture*>& textures, const std::vector<const Material*>& materials,
                              const std::vector<const Mesh*>& meshes, const std::vector<const Sprite*>& sprites);
// While a batch is open, a retired sprite is only noted; when the last batch closes, every renderer, mask, sprite
// shape, tilemap and static batch is swept once for all of them, instead of once per sprite. UnloadUnusedAssets
// retires thousands of sprites at once (Rubinite's scene changes: ~2,000, each sweep over every SpriteRenderer).
// Close it before the graveyard is flushed: until then the renderers may still point at the retired sprites.
void begin_sprite_forget_batch();
void end_sprite_forget_batch();
// Opens a batch for its scope and closes it on every exit, an exception included, so a batch can't stay open and
// leave later sprite retirements queued but never swept.
struct SpriteForgetBatch {
    explicit SpriteForgetBatch(bool on) : on_(on) { if (on_) begin_sprite_forget_batch(); }
    ~SpriteForgetBatch() { if (on_) end_sprite_forget_batch(); }
    SpriteForgetBatch(const SpriteForgetBatch&) = delete;
    SpriteForgetBatch& operator=(const SpriteForgetBatch&) = delete;
private:
    bool on_;
};

}  // namespace radical::render

namespace radical {
inline bool class_is_renderer_base(ClassID id) {
    switch (id) {
        case ClassID::SpriteRenderer:
        case ClassID::MeshRenderer:
        case ClassID::SkinnedMeshRenderer:
        case ClassID::Renderer:
        case ClassID::SpriteShapeRenderer:
        case ClassID::SpriteMask:
        case ClassID::TilemapRenderer:
        case ClassID::LineRenderer:
        case ClassID::TrailRenderer:
        case ClassID::ParticleSystemRenderer:
            return true;
        default:
            return false;
    }
}
RADICAL_OBJECT_CAST_CLASS_ID(render::Sprite, ClassID::Sprite);
RADICAL_OBJECT_CAST_PRED(render::Renderer, class_is_renderer_base);
RADICAL_OBJECT_CAST_CLASS_ID(render::SpriteRenderer, ClassID::SpriteRenderer);
RADICAL_OBJECT_CAST_CLASS_ID(render::MeshFilter, ClassID::MeshFilter);
RADICAL_OBJECT_CAST_CLASS_ID(render::MeshRenderer, ClassID::MeshRenderer);
RADICAL_OBJECT_CAST_CLASS_ID(render::SkinnedMeshRenderer, ClassID::SkinnedMeshRenderer);
RADICAL_OBJECT_CAST_CLASS_ID(render::SpriteShapeRenderer, ClassID::SpriteShapeRenderer);
RADICAL_OBJECT_CAST_CLASS_ID(render::SpriteMask, ClassID::SpriteMask);
RADICAL_OBJECT_CAST_CLASS_ID(render::SortingGroup, ClassID::SortingGroup);
}  // namespace radical
