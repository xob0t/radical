// uGUI native objects and rendering: Canvas, CanvasGroup, CanvasRenderer.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/object.h"
#include "render/geometry_pool.h"
#include "render/matrix.h"
#include "render/objects.h"

namespace radical::render {

struct CanvasDrawCache;

class Canvas final : public Behaviour {
public:
    Canvas();
    ~Canvas() override;
    void on_retire() override;

    int32_t render_mode = 0;  // 0 ScreenSpaceOverlay, 1 ScreenSpaceCamera, 2 WorldSpace
    Camera* world_camera = nullptr;
    float plane_distance = 100.0f;
    bool pixel_perfect = false;
    bool receives_events = true;
    bool override_sorting = false;
    bool override_pixel_perfect = false;
    float normalized_sorting_grid_size = 0.1f;
    bool vertex_color_always_gamma_space = false;
    int32_t additional_shader_channels = 0;
    int32_t update_rect_transform_for_standalone = 0;
    int32_t sorting_layer_id = 0;
    int32_t sorting_order = 0;
    int32_t target_display = 0;
    float scale_factor = 1.0f;
    float reference_pixels_per_unit = 100.0f;
    int32_t render_order = 0;
    // Monotonic sequence assigned when active+enabled (serialized file order at scene load, then activation order
    // at runtime); 0 while inactive. Unity leaves equal-sortingOrder overlay order undocumented, and this tie-break
    // matches the shipped game's observed startup behaviour.
    uint64_t enable_order = 0;
    // Per-canvas structural generation bumped on every live Canvas along an edited UI node's
    // ancestor chain so hierarchy/active edits inside one canvas invalidate both root and nested
    // CanvasDrawCaches without invalidating unrelated canvases.
    uint64_t structure_gen = 0;
    // Per-canvas transform generation bumped when a watched Transform under this Canvas changes,
    // allowing unchanged canvases to skip walking CanvasDrawCache::transforms when unrelated world
    // objects or other canvases move.
    uint64_t transform_gen = 1;
    // Changes to renderer inputs (including skipped renderers) are independent of layout and structure.
    uint64_t renderer_gen = 1;
    // Pixel-perfect CanvasRenderer move tracking (Unity sends OnRectTransformDimensionsChange after
    // willRenderCanvases to every CanvasRenderer under an active pixel-perfect screen-space Canvas
    // whose transform or ancestor transform changed).
    uint64_t pp_transform_gen = 1;
    uint64_t pp_last_sync_transform_gen = 0;
    uint64_t pp_last_sync_structure_gen = 0;
    uint64_t pp_last_sync_ui_structure_gen = 0;
    uint64_t pp_last_sync_root_tver = 0;
    uint32_t pp_last_sync_subtree_ver = 0;
    bool pp_watching = false;
    // Small list of recently mutated watched Transforms for O(dirty) transform validation on larger
    // canvases (> WatchedTransformSet::kInlineMax nodes). Values > kMaxDirtyTransforms mean overflow.
    static constexpr uint8_t kMaxDirtyTransforms = 4;
    const Transform* dirty_transforms[kMaxDirtyTransforms]{};
    uint8_t dirty_transform_count = 0;
    // Slot index in ActiveCanvasTable (-1 when not indexed).
    int32_t active_slot = -1;
    // Slot index in the active draw-cache registry (-1 when no draw_cache is allocated).
    int32_t cached_list_slot = -1;

    // Tracks last driven RectTransform dimensions so changes trigger OnRectTransformDimensionsChange,
    // plus cached inputs for fast no-op skip across prepare_canvases()'s three passes.
    struct DrivenAncestor {
        const Transform* t = nullptr;
        uint64_t transform_version = 0;
    };
    static constexpr int kMaxDrivenAncestors = 8;
    float last_driven_w = -1.0f;
    float last_driven_h = -1.0f;
    const RectTransform* driven_rt = nullptr;
    const Transform* driven_parent = nullptr;
    const Camera* driven_cam = nullptr;
    uint64_t driven_rt_ver = 0;
    uint64_t driven_drive_gen = 0;
    uint64_t driven_reparent_gen = 0;
    Rect driven_pr{0.0f, 0.0f, 0.0f, 0.0f};
    float driven_sf = -1.0f;
    float driven_plane_distance = 0.0f;
    float driven_cam_lens = 0.0f;
    DrivenAncestor driven_parent_chain[kMaxDrivenAncestors]{};
    DrivenAncestor driven_cam_chain[kMaxDrivenAncestors]{};
    int8_t driven_parent_depth = -1;  // -1: deeper than kMaxDrivenAncestors
    int8_t driven_cam_depth = -1;
    bool driven_cam_ortho = false;
    bool driven_valid = false;

    // Cached root_canvas() for nested canvases, invalidated on reparent, Canvas class change, enable toggle, or graveyard flush.
    mutable Canvas* cached_root_ = nullptr;
    mutable uint64_t cached_root_reparent_gen_ = 0;
    mutable uint64_t cached_root_canvas_gen_ = 0;
    mutable uint64_t cached_root_gy_epoch_ = 0;
    mutable uint64_t cached_root_enable_gen_ = 0;

    // Lazily allocated cache of built UI batches & GPU buffers for unchanged canvas subtrees.
    mutable std::unique_ptr<CanvasDrawCache> draw_cache;

    Camera* live_world_camera() const;
    // Plain structural ancestor check ignoring activity/enabled state: used to gate RectTransform layout driving
    // so an inactive nested canvas (whose managed isRootCanvas is true) never overwrites its own RectTransform.
    bool has_ancestor_canvas() const;
    Canvas* root_canvas() const;
    bool is_root_canvas() const {
        if (!enabled || !game_object || game_object->is_destroyed() || !game_object->active_in_hierarchy()) return true;
        Transform* t = game_object->transform();
        if (!t || !t->parent) return true;
        return root_canvas() == this;
    }
    Rect pixel_rect() const;
    Vector2 rendering_display_size() const;
    // What Canvas.renderMode and Canvas.worldCamera return: a nested canvas answers with its root canvas's (its own
    // serialized values are ignored while it is nested), so a GraphicRaycaster on a nested canvas raycasts through
    // the root's camera. In Unity, ScreenSpaceCamera with a null worldCamera reports ScreenSpaceOverlay (0).
    int32_t effective_render_mode() const {
        const Canvas* root = root_canvas();
        if (root->render_mode == 1 && !root->live_world_camera()) return 0;
        return root->render_mode;
    }
    bool effective_pixel_perfect() const {
        if (override_pixel_perfect) return pixel_perfect;
        Canvas* root = root_canvas();
        return root ? root->pixel_perfect : pixel_perfect;
    }
    Camera* effective_world_camera() const { return root_canvas()->live_world_camera(); }
    int32_t effective_sorting_layer_id() const;
    int32_t effective_sorting_order() const;
    void update_rect_transform(bool notify_dimensions_change = true);
};

class CanvasGroup final : public Behaviour {
public:
    CanvasGroup() : Behaviour(ClassID::CanvasGroup, DeferRegister{}) { register_object(); }
    ~CanvasGroup() override { begin_destroy(); }

    float alpha = 1.0f;
    bool interactable = true;
    bool blocks_raycasts = true;
    bool ignore_parent_groups = false;
};

// Snapshot of a Mesh copied at CanvasRenderer.SetMesh time (UnityEngine.UI.Graphic reuses one
// shared static worker Mesh across every Image/Text, so CanvasRenderer must own a copy).
struct CanvasMesh {
    struct Channel {
        int ch = 0;
        gfx::AttribFormat format = gfx::AttribFormat::Float32;
        uint8_t dim = 0;
        std::vector<uint8_t> data;
    };
    struct SubMesh {
        int topology = 0;
        bool index32 = false;
        int32_t base_vertex = 0;
        uint32_t index_count = 0;
        std::vector<uint8_t> data;
    };
    int32_t vertex_count = 0;
    uint32_t source_mesh_rev = 0;  // low 32 bits of Mesh::revision() (used when rev <= UINT32_MAX); fits padding
    std::vector<Channel> channels;
    std::vector<SubMesh> submeshes;

    void clear() {
        vertex_count = 0;
        source_mesh_rev = 0;
        channels.clear();
        submeshes.clear();
    }
    bool empty() const { return vertex_count <= 0 || submeshes.empty(); }
    const Channel* find_channel(int ch) const {
        for (const Channel& c : channels)
            if (c.ch == ch) return &c;
        return nullptr;
    }
};

class CanvasRenderer final : public Component {
public:
    CanvasRenderer() : Component(ClassID::CanvasRenderer, DeferRegister{}) { register_object(); }
    ~CanvasRenderer() override;
    void on_retire() override;

    struct SecondaryTexture {
        std::string name;
        Texture* texture = nullptr;
    };
    // Render payload allocated on demand when mesh, materials, textures, or clipping are set.
    struct Data {
        struct GpuCache {
            const gfx::Device* dev = nullptr;
            uint64_t mesh_version = 0;
            Matrix4 to_canvas = Matrix4::identity();
            Color color{1, 1, 1, 1};
            float eff_a = 1.0f;
            geometry::Span ib;
            geometry::Span vb;
            uint32_t ib_bytes = 0;
            uint32_t vb_bytes = 0;
            uint32_t vb_stride = 0;
            uint32_t vb_vertex_count = 0;
            uint16_t vb_channel_mask = 0;
            bool has_state = false;
            bool promote_tried = false;

            ~GpuCache() { release_all(); }
            void release_vb();
            void release_ib();
            void release_all();
        };

        ~Data();

        Rect clip_rect{0, 0, 0, 0};
        Vector2 clipping_softness{0, 0};
        Mesh* source_mesh = nullptr;  // last Mesh passed to SetMesh (for GetMesh)
        CanvasMesh mesh_data;
        uint64_t mesh_version = 1;
        std::vector<Material*> materials;
        std::vector<Material*> pop_materials;
        Texture* texture = nullptr;
        Texture* alpha_texture = nullptr;
        std::vector<SecondaryTexture> secondary_textures;
        mutable std::unique_ptr<GpuCache> gpu_cache;
    };

    const Color& color() const { return color_; }
    int32_t absolute_depth() const { return depth_; }
    int32_t relative_depth() const { return depth_; }
    bool cull_transparent_mesh() const { return cull_transparent_mesh_; }
    bool cull() const { return cull_; }
    bool has_pop_instruction() const { return has_pop_instruction_; }
    bool has_rect_clipping() const { return has_rect_clipping_; }

    void set_depth(int32_t v);
    void set_cull_transparent_mesh(bool v);
    void set_cull(bool v);
    void set_has_pop_instruction(bool v);
    void set_color(const Color& v);
    void enable_rect_clipping(const Rect& rect);
    void disable_rect_clipping();
    void set_clipping_softness(const Vector2& v);

private:
    void renderer_changed();
    Data& allocate_data() {
        if (!data_) data_ = std::make_unique<Data>();
        return *data_;
    }
    Color color_{1, 1, 1, 1};
    int32_t depth_ = -1;
    bool cull_transparent_mesh_ = true;
    bool cull_ = false;
    bool has_pop_instruction_ = false;
    bool has_rect_clipping_ = false;
    std::unique_ptr<Data> data_;
    friend void forget_texture_in_ui(const Texture*);
    friend void forget_material_in_ui(const Material*);
    friend void forget_mesh_in_ui(const Mesh*);
    friend void forget_assets_in_ui(const std::vector<const Texture*>&, const std::vector<const Material*>&,
                                    const std::vector<const Mesh*>&);

public:
    bool has_moved = false;
    bool mesh_all_alpha_zero = false;  // cached from mesh_data's 4-component COLOR channel
    bool mesh_all_collapsed = false;   // cached from mesh_data Float32 positions (zero-area)
    uint64_t pp_transform_ver = 0;     // last ancestor-chain transform_version observed by pixel-perfect Canvas pass

    const Data* data() const { return data_.get(); }
    // Begin a native edit. Do not retain a mutable reference across a draw.
    Data& ensure_data() {
        renderer_changed();
        return allocate_data();
    }

    void set_mesh(Mesh* m);
    void clear();
    float inherited_alpha() const;
};

// Default UI materials (cached, backed by UI/Default and UI/DefaultETC1).
Material* default_canvas_material();
Material* default_canvas_etc1_material();
Material* default_canvas_text_material();

// Per-frame canvas lifecycle & rendering (called by render_frame in renderer.cpp).
// Returns immediately when no live Canvas exists.
void prepare_canvases();
// Draws a single Canvas subtree (used by camera scene sorting for ScreenSpaceCamera/WorldSpace
// canvases, and by render_overlay_canvases for ScreenSpaceOverlay canvases).
void draw_canvas_tree(Canvas* canvas, bool is_overlay, uint32_t camera_culling_mask);
// O(1) lock-free check whether any active Canvas may match `culling_mask`.
bool has_active_canvases_in_mask(uint32_t culling_mask);
// Collects active ScreenSpaceCamera / WorldSpace canvases (including overrideSorting sub-canvases)
// that should draw in `cam`.
void canvases_for_camera(Camera* cam, std::vector<Canvas*>& out);
std::vector<Canvas*> canvases_for_camera(Camera* cam);
// Tracks canvas activation order (serialized file order at scene load, then active+enabled order at runtime).
// Unity documents equal-sortingOrder overlay order as undefined; this deterministic tie-break matches the shipped
// game's observed startup behaviour instead of depending on recursive transform-load creation order.
// Returns true iff `c` is currently live and active.
bool sync_canvas_enable_order(Canvas* c);
void reset_canvas_enable_order(Canvas* c);
// Collects active ScreenSpaceOverlay canvases sorted in render order.
std::vector<Canvas*> sorted_overlay_canvases();
// Renders all active ScreenSpaceOverlay canvases onto the back buffer after cameras finish.
void render_overlay_canvases();

// RectTransformUtility.RectangleContainsScreenPoint: whether the screen point's ray (the camera's,
// or from (x, y, -100) along +z without one) meets the rect where it is drawn. The ray goes into
// the rect's local space through the inverse of its whole local-to-world matrix (parents' scale
// included) and meets the plane z = 0 there, in front of its origin; a ray parallel to the plane
// misses. `padding` (left, bottom, right, top; Graphic.raycastPadding) shrinks the rect.
bool rect_contains_screen_point(const RectTransform* rt, const Vector2& screen_point, const Camera* cam,
                                const Vector4& padding);

// A script set a RectTransform's anchors or sizeDelta, or reparented it (its rect was `before`): when that changed its
// size, Unity's dimension messages go out at once, children first (the conformance probe childdims): each child
// RectTransform whose size changed with it, the same way down; then the RectTransform's own behaviours'
// OnRectTransformDimensionsChange; then, when its parent's sendChildDimensionsChange is on, the parent's behaviours'
// OnChildRectTransformDimensionsChange (uGUI's LayoutGroup lays its children out again on it). TextMeshPro measures
// its text again on the first.
void rect_transform_resized(RectTransform* rt, const Rect& before);
// Sends OnRectTransformDimensionsChange directly to `go`'s behaviours (including disabled behaviours and inactive
// GameObjects), matching Unity's Canvas.scaleFactor self notification.
void notify_go_dimensions_change(GameObject* go);
// An Animator is about to write a RectTransform's size or anchors: its rect from before the pass's first write is
// kept, and flush_animated_rect_transforms() (after the animation passes) notifies as above, once per RectTransform.
void rect_transform_animated(RectTransform* rt);
void flush_animated_rect_transforms();
// Which dimension message: OnRectTransformDimensionsChange, or OnChildRectTransformDimensionsChange.
enum class DimensionMessage : uint8_t { Self, Child };
// TEST-ONLY: called with each behaviour's instance id and the message as a dimension message goes to it (also when it
// has no managed class, as in tests); null turns it off.
using DimensionsChangeObserver = void (*)(int32_t behaviour_id, DimensionMessage message);
void set_dimensions_change_observer_for_test(DimensionsChangeObserver observer);

// Reference cleanup hooks called when a Texture, Material, Mesh, or Camera is retired.
void forget_texture_in_ui(const Texture* t);
void forget_material_in_ui(const Material* m);
void forget_mesh_in_ui(const Mesh* m);
void forget_assets_in_ui(const std::vector<const Texture*>& textures, const std::vector<const Material*>& materials,
                         const std::vector<const Mesh*>& meshes);
void forget_camera_in_ui(const Camera* c);

// TEST-ONLY: override RADICAL_CANVAS_CACHE (-1: env default, 0: off, 1: on) and inspect dirty-skip counters.
struct CanvasCacheStats {
    uint64_t renderer_scan_skips = 0;
    uint64_t prepare_root_skips = 0;
    uint64_t pixel_perfect_scans = 0;
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t empty_fast_skips = 0;
    uint64_t xform_gen_skips = 0;
    uint64_t xform_version_skips = 0;
    uint64_t xform_sparse_skips = 0;
    uint64_t skipped_renderers_watched = 0;
    uint64_t rect_drive_fast_skips = 0;
    uint64_t prepare_pass_skips = 0;
    uint64_t mvp_env_skips = 0;
};
void set_canvas_cache_for_test(int mode);
CanvasCacheStats canvas_cache_stats_for_test();
void reset_canvas_cache_stats_for_test();
// TEST-ONLY: called from prepare_canvases() right after preWillRenderCanvases (stage 0) and
// willRenderCanvases (stage 1) so headless tests without a managed runtime can exercise mid-prepare mutations.
using PrepareCanvasCallbackForTest = void (*)(int stage);
void set_prepare_canvas_callback_for_test(PrepareCanvasCallbackForTest cb);

}  // namespace radical::render

namespace radical {
RADICAL_OBJECT_CAST_CLASS_ID(render::Canvas, ClassID::Canvas);
RADICAL_OBJECT_CAST_CLASS_ID(render::CanvasGroup, ClassID::CanvasGroup);
RADICAL_OBJECT_CAST_CLASS_ID(render::CanvasRenderer, ClassID::CanvasRenderer);
}  // namespace radical
