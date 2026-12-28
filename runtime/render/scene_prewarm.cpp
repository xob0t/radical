// Scene-scoped texture and device working-set prewarming; see scene_prewarm.h.
#include "render/scene_prewarm.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_set>

#include "animation/data.h"
#include "animation/objects.h"
#include "assets/assets.h"
#include "assets/managed_fields.h"
#include "core/env_switch.h"
#include "core/log.h"
#include "core/object.h"
#include "core/platform.h"
#include "core/profile.h"
#ifdef __vita__
#include "gfx/gxm/gxm.h"
#endif
#include "particles/particles.h"
#include "player/director.h"
#include "render/formats.h"
#include "render/lightmap.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/sprite.h"
#include "render/texture_subst.h"
#include "render/tilemap.h"
#include "render/ui.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"
#include "core/mutex.h"

namespace radical::render {

namespace {

int64_t (*g_c_heap_probe)() = nullptr;
bool g_prewarm_reclaim_installed = false;
bool g_cold_reclaim_installed = false;
uint32_t g_cold_idle_frames_override = 0;
ColdTextureReclaimStats g_cold_stats{};

bool prewarm_enabled() {
    return env_switch("RADICAL_SCENE_PREWARM", true);
}

bool prewarm_active_only() {
    return env_switch("RADICAL_PREWARM_ACTIVE_ONLY", false);
}

bool cold_lru_evict_enabled() {
    static bool logged_off = false;
    const bool on = env_switch("RADICAL_CDRAM_LRU_EVICT", true);
    if (!on && !logged_off) {
        logged_off = true;
        RLOG("texture", "cold-texture CDRAM LRU eviction disabled (RADICAL_CDRAM_LRU_EVICT=0)");
    }
    return on;
}

uint32_t cold_idle_frames() {
    return g_cold_idle_frames_override > 0 ? g_cold_idle_frames_override : kDefaultColdTextureIdleFrames;
}

size_t estimate_texture_gpu_bytes(const Texture2D* tex, gfx::Device* dev, bool* is_substituted = nullptr) {
    if (is_substituted) *is_substituted = false;
    if (!tex || !dev) return 0;
    gfx::TextureDesc d;
    if (tex->stored_width <= 0 && tex->source && !tex->source_loaded &&
        texture_subst::stored_desc(tex->source.file->name(), tex->source.path_id, d.width, d.height, d.format,
                                   d.mips)) {
        if (is_substituted) *is_substituted = true;
    } else {
        int w = 0, h = 0;
        tex->sampled_size(w, h);
        if (w <= 0 || h <= 0) return 0;
        d.width = w;
        d.height = h;
        d.format = tex->stored_width > 0 ? tex->pixel_format : fmt::to_device(tex->graphics_format);
        if (d.format == gfx::Format::Unknown) d.format = gfx::Format::RGBA8;
        d.mips = tex->stored_mips > 0 ? tex->stored_mips : std::max(1, tex->mip_count);
    }
    if (!dev->texture_supported(d)) {
        d.format = gfx::Format::RGBA8;
        d.mips = 1;
    }
    return dev->texture_memory_for(d);
}

}  // namespace

ScenePrewarmStats prewarm_objects_textures(const std::vector<Object*>& roots, int32_t scope_scene_handle,
                                           bool speculative_roots) {
    ScenePrewarmStats stats;
    if (!prewarm_enabled()) return stats;
    gfx::Device* dev = device();
    if (!dev || roots.empty()) return stats;

    static profile::Counter* const prof_prewarm = profile::counter("render: scene_texture_prewarm");
    profile::Scope timed(prof_prewarm);
    const double t0 = platform::now();

    std::unordered_set<const Object*> visited;
    std::unordered_set<const Object*> visited_active;
    visited.reserve(roots.size() * 4 + 64);
    visited_active.reserve(roots.size() * 4 + 64);
    struct QueueItem {
        Object* obj = nullptr;
        bool from_inactive = false;
        bool walk_inactive_subtree = false;
    };
    std::vector<QueueItem> queue;
    queue.reserve(roots.size() * 2 + 64);
    std::vector<Texture2D*> textures;
    std::unordered_set<Texture2D*> active_textures;
    std::vector<Object*> managed_refs;

    std::unordered_set<const Object*> root_set;
    root_set.reserve(roots.size() * 2 + 16);
    for (Object* r : roots) {
        if (r && !r->is_destroyed()) root_set.insert(r);
    }

    // Separate active scene / prefab traversal (full: SpriteRenderer, Tilemap, Canvas, MonoBehaviour,
    // Animator, ParticleSystem) from inactive scene GameObjects (which may include disabled alternate
    // title backgrounds or closed menus, so on inactive non-prefab scene GameObjects we only prewarm
    // Animators, ParticleSystems/ParticleSystemRenderers, Tilemaps, and referenced prefab assets —
    // e.g. inactive boss/enemy actors and pooled attack VFX waiting for SetActive(true)).
    auto is_in_scene_scope = [&](const Object* o) -> bool {
        if (!o || o->is_destroyed()) return false;
        if (scope_scene_handle <= 0) return true;
        if (o->class_id == ClassID::GameObject) {
            const auto* go = static_cast<const GameObject*>(o);
            if (go->persistent_asset) return true;
            return go->scene_handle == scope_scene_handle || root_set.count(go) != 0;
        }
        if (o->is_component()) {
            const auto* c = static_cast<const Component*>(o);
            if (!c->game_object) return true;
            if (c->game_object->is_destroyed()) return false;
            if (c->game_object->persistent_asset) return true;
            return c->game_object->scene_handle == scope_scene_handle || root_set.count(c) != 0 ||
                   root_set.count(c->game_object) != 0;
        }
        return true;
    };

    auto is_full_scope = [&](const Object* o) -> bool {
        if (!is_in_scene_scope(o)) return false;
        if (scope_scene_handle <= 0) return true;
        if (o->class_id == ClassID::GameObject) {
            const auto* go = static_cast<const GameObject*>(o);
            return go->persistent_asset || go->active_in_hierarchy();
        }
        if (o->is_component()) {
            const auto* c = static_cast<const Component*>(o);
            return !c->game_object || c->game_object->persistent_asset || c->game_object->active_in_hierarchy();
        }
        return true;
    };

    auto is_scene_inactive_go = [&](const Object* o) -> bool {
        if (!o || o->is_destroyed() || o->class_id != ClassID::GameObject) return false;
        const auto* go = static_cast<const GameObject*>(o);
        if (go->persistent_asset || go->active_in_hierarchy()) return false;
        return scope_scene_handle <= 0 || go->scene_handle == scope_scene_handle || root_set.count(go) != 0;
    };

    bool current_from_inactive = false;
    bool current_walk_inactive_subtree = false;
    auto enqueue = [&](Object* o) {
        if (!is_full_scope(o)) return;
        if (!current_from_inactive) {
            if (visited_active.insert(o).second) {
                visited.insert(o);
                queue.push_back({o, false, false});
            }
        } else {
            if (visited.insert(o).second) queue.push_back({o, true, false});
        }
    };

    const bool active_only = prewarm_active_only();

    // Enqueues an explicitly listed speculative root (e.g. first-use Texture2D preload) with
    // lower/reclaimable upload priority, independent of RADICAL_PREWARM_ACTIVE_ONLY hierarchy filtering.
    auto enqueue_speculative_root = [&](Object* o) {
        if (!o || o->is_destroyed()) return;
        if (visited.insert(o).second) queue.push_back({o, true, false});
    };

    // Enqueues an Animator/ParticleSystem/Tilemap component directly even when its owning scene
    // GameObject is currently inactive (e.g. a boss/enemy or pooled VFX child waiting for SetActive).
    auto enqueue_inactive_component = [&](Object* o) {
        if (active_only || !o || o->is_destroyed()) return;
        if (visited.insert(o).second) queue.push_back({o, true, false});
    };

    // Enqueues an inactive scene GameObject or component explicitly bound by an active
    // PlayableDirector (e.g. an ActivationTrack-controlled cutscene/dialogue UI subtree),
    // walking its scene-scoped GameObject/component hierarchy as speculative inactive textures.
    auto enqueue_inactive_subtree = [&](Object* o) {
        if (!is_in_scene_scope(o)) return;
        if (is_full_scope(o)) {
            enqueue(o);
            return;
        }
        if (active_only) return;
        if (visited.insert(o).second) queue.push_back({o, true, true});
    };

    auto enqueue_sheet = [&](const PropertySheet& sheet) {
        for (const auto& [id, pv] : sheet.all()) {
            (void)id;
            if (Texture* t = pv.texture()) enqueue(t);
        }
    };

    auto is_prewarmable_inactive_component = [](ClassID id) {
        return id == ClassID::Animator || id == ClassID::ParticleSystem ||
               id == ClassID::ParticleSystemRenderer || id == ClassID::Tilemap ||
               id == ClassID::TilemapRenderer;
    };

    for (Object* r : roots) {
        if (speculative_roots) {
            enqueue_speculative_root(r);
        } else if (is_scene_inactive_go(r)) {
            if (!active_only) {
                auto* go = static_cast<GameObject*>(r);
                for (Component* c : go->components) {
                    if (c && !c->is_destroyed() && is_prewarmable_inactive_component(c->class_id)) {
                        enqueue_inactive_component(c);
                    }
                }
            }
        } else if (r && !r->is_destroyed() && r->is_component() && is_prewarmable_inactive_component(r->class_id)) {
            if (active_only) enqueue(r);
            else enqueue_inactive_component(r);
        } else {
            enqueue(r);
        }
    }

    std::unordered_set<Texture2D*> seen_tex_list;
    size_t head = 0;
    while (head < queue.size()) {
        Object* o = queue[head].obj;
        current_from_inactive = queue[head].from_inactive;
        current_walk_inactive_subtree = queue[head].walk_inactive_subtree;
        head++;
        if (!o || o->is_destroyed()) continue;
        stats.objects_visited++;

        // A component reference to a prefab (e.g., an object-pool prefab field typed as a script or
        // ParticleSystem) should walk the prefab's full GameObject hierarchy too.
        if (o->is_component()) {
            auto* c = static_cast<Component*>(o);
            if (c->game_object && !c->game_object->is_destroyed() && c->game_object->persistent_asset) {
                enqueue(c->game_object);
            }
        }

        switch (o->class_id) {
            case ClassID::Texture2D: {
                auto* t = static_cast<Texture2D*>(o);
                if (!current_from_inactive) active_textures.insert(t);
                if (seen_tex_list.insert(t).second) textures.push_back(t);
                break;
            }
            case ClassID::GameObject: {
                auto* go = static_cast<GameObject*>(o);
                for (Component* c : go->components) {
                    if (current_walk_inactive_subtree) enqueue_inactive_subtree(c);
                    else enqueue(c);
                }
                if (Transform* tr = go->transform()) {
                    for (Transform* child : tr->children) {
                        if (child && !child->is_destroyed() && child->game_object) {
                            if (current_walk_inactive_subtree) enqueue_inactive_subtree(child->game_object);
                            else enqueue(child->game_object);
                        }
                    }
                }
                break;
            }
            case ClassID::Transform:
            case ClassID::RectTransform: {
                auto* tr = static_cast<Transform*>(o);
                if (tr->game_object) {
                    if (current_walk_inactive_subtree) enqueue_inactive_subtree(tr->game_object);
                    else enqueue(tr->game_object);
                }
                break;
            }
            case ClassID::Sprite: {
                auto* sp = static_cast<Sprite*>(o);
                enqueue(sp->texture);
                enqueue(sp->alpha_texture);
                for (const Sprite::SecondaryTexture& st : sp->secondary_textures) enqueue(st.texture);
                break;
            }
            case ClassID::Material: {
                auto* m = static_cast<Material*>(o);
                enqueue_sheet(m->props);
                break;
            }
            case ClassID::Tilemap: {
                auto* tm = static_cast<Tilemap*>(o);
                for (Sprite* sp : tm->sprites) enqueue(sp);
                for (const Tilemap::Anim& anim : tm->anims) {
                    for (Sprite* sp : anim.sprites) enqueue(sp);
                }
                for (int32_t id : tm->assets) enqueue(find_object(id));
                for (int32_t id : tm->objects_to_instantiate) enqueue(find_object(id));
                break;
            }
            case ClassID::ParticleSystem: {
                auto* ps = static_cast<particles::ParticleSystem*>(o);
                if (ps->config) {
                    if (const auto* ts = ps->config->texture_sheet.raw()) {
                        for (int32_t sid : ts->sprite_ids) enqueue(find_object(sid));
                    }
                    if (const auto* sub = ps->config->sub_emitters.raw()) {
                        for (const particles::SubEmitter& se : sub->emitters)
                            enqueue(find_object(se.system_id));
                    }
                }
                break;
            }
            case ClassID::CanvasRenderer: {
                auto* cr = static_cast<CanvasRenderer*>(o);
                if (const CanvasRenderer::Data* d = cr->data()) {
                    enqueue(d->texture);
                    enqueue(d->alpha_texture);
                    for (const CanvasRenderer::SecondaryTexture& st : d->secondary_textures)
                        enqueue(st.texture);
                    for (Material* m : d->materials) enqueue(m);
                    for (Material* m : d->pop_materials) enqueue(m);
                }
                break;
            }
            case ClassID::Animator: {
                auto* anim = static_cast<Animator*>(o);
                enqueue(anim->controller);
                break;
            }
            case ClassID::AnimatorController: {
                auto* ctrl = static_cast<RuntimeAnimatorController*>(o);
                for (AnimationClip* clip : ctrl->clips) enqueue(clip);
                break;
            }
            case ClassID::AnimatorOverrideController: {
                auto* ctrl = static_cast<RuntimeAnimatorController*>(o);
                // Follow the effective clips only so overridden base clips that can never play are
                // not prewarmed into fast texture memory.
                std::vector<AnimationClip*> resolved = ctrl->all_clips();
                if (!resolved.empty()) {
                    for (AnimationClip* clip : resolved) enqueue(clip);
                } else {
                    // Fallback for synthetic controllers without ControllerData (e.g. unit tests).
                    const RuntimeAnimatorController* base = ctrl->base_controller;
                    for (int depth = 0; base && base->clips.empty() && base->base_controller && depth < 8; depth++)
                        base = base->base_controller;
                    if (base) {
                        for (AnimationClip* clip : base->clips) {
                            AnimationClip* eff = clip;
                            for (const auto& [orig, ov] : ctrl->overrides) {
                                if (orig == clip && ov) {
                                    eff = ov;
                                    break;
                                }
                            }
                            enqueue(eff);
                        }
                    }
                    for (const auto& [orig, ov] : ctrl->overrides) {
                        if (ov) enqueue(ov);
                        else if (!base) enqueue(orig);
                    }
                }
                break;
            }
            case ClassID::AnimationClip: {
                auto* clip = static_cast<AnimationClip*>(o);
                if (!clip->data && (!clip->source || !clip->has_pptr_curves)) break;
                const auto& cd = clip->ensure_bindings();
                if (!cd || cd->pptrs.empty()) break;
                const anim::ClipData& d = *cd;
                const size_t n = d.pptrs.size();
                for (size_t i = 0; i < n; i++) {
                    // Read already-resolved entries without mutating ClipData::pptr_resolved/pptr_ids.
                    Object* resolved = nullptr;
                    bool already_resolved = false;
                    {
                        std::lock_guard<platform::Mutex> lock(d.resolve_mutex);
                        if (i < d.pptr_resolved.size() && d.pptr_resolved[i]) {
                            already_resolved = true;
                            if (i < d.pptr_ids.size() && d.pptr_ids[i]) resolved = find_object(d.pptr_ids[i]);
                        }
                    }
                    if (!already_resolved && d.file && assets::is_open()) {
                        // Inspect serialized class ID without loading; only materialize pure native
                        // Sprite/Texture2D assets (never MonoBehaviour/ScriptableObject or anything
                        // that can run managed code / OnEnable during prewarm).
                        serialize::unity::PPtr p;
                        p.file_id = d.pptrs[i].file_id;
                        p.path_id = d.pptrs[i].path_id;
                        const serialize::ObjectHandle h = assets::db().resolve(d.file, p);
                        if (h) {
                            const int32_t cid = h.class_id();
                            if (cid == int32_t(ClassID::Sprite) || cid == int32_t(ClassID::Texture2D)) {
                                resolved = assets::load(h);
                            }
                        }
                    }
                    if (resolved &&
                        (resolved->class_id == ClassID::Sprite || resolved->class_id == ClassID::Texture2D)) {
                        enqueue(resolved);
                    }
                }
                break;
            }
            case ClassID::PlayableDirector: {
                auto* pd = static_cast<PlayableDirector*>(o);
                enqueue(pd->playable_asset());
                for (const auto& sb : pd->scene_bindings) {
                    Object* target = find_object(sb.value_id);
                    // Timeline tracks (e.g. AnimationTrack -> Animator) commonly bind a component on an
                    // inactive actor rather than the GameObject itself. That component may already be
                    // marked visited by the inactive-component pass and wouldn't walk sibling renderers
                    // or children, so normalize bound components to their owning GameObject.
                    if (target && !target->is_destroyed() && target->is_component()) {
                        auto* comp = static_cast<Component*>(target);
                        if (comp->game_object) target = comp->game_object;
                    }
                    enqueue_inactive_subtree(target);
                }
                break;
            }
            case ClassID::MonoBehaviour: {
                // Covers MonoBehaviours (UI Image, TMP_Text, pool managers, ...) and ScriptableObjects
                // (TileBase, FontAssets, attack/effect data configs, TimelineAssets, ...).
                Il2CppClass* klass = o->managed_class;
                Il2CppObject* managed_obj = managed::wrapper_of(o);
                if (managed_obj && klass) {
                    managed_refs.clear();
                    assets::collect_managed_object_refs(managed_obj, klass, managed_refs);
                    for (Object* ref : managed_refs) enqueue(ref);
                }
                break;
            }
            default:
                break;
        }

        if (class_is_renderer_base(o->class_id)) {
            auto* r = static_cast<Renderer*>(o);
            const size_t sc = r->shared_material_count();
            for (size_t i = 0; i < sc; i++) enqueue(r->shared_material(i));
            const size_t mc = r->material_count();
            for (size_t i = 0; i < mc; i++) enqueue(r->active_material(i));
            if (const PropertySheet* pb = r->property_block_if_any()) enqueue_sheet(*pb);
            if (r->has_property_block && r->rare_) {
                for (const auto& slot : r->rare_->material_property_blocks) enqueue_sheet(slot.props);
            }

            if (o->class_id == ClassID::SpriteRenderer) {
                enqueue(static_cast<SpriteRenderer*>(o)->sprite);
            } else if (o->class_id == ClassID::SpriteMask) {
                enqueue(static_cast<SpriteMask*>(o)->sprite);
            } else if (o->class_id == ClassID::SpriteShapeRenderer) {
                auto* ssr = static_cast<SpriteShapeRenderer*>(o);
                enqueue(ssr->fill_texture);
                for (Sprite* sp : ssr->sprites) enqueue(sp);
            }
        }
    }

    stats.textures_found = textures.size();

    // Filter to textures that still need decoding/uploading and estimate their shared GPU footprint.
    struct PendingTex {
        Texture2D* tex = nullptr;
        size_t est_bytes = 0;
        bool is_substituted = false;
        bool from_inactive = false;
        bool has_pack_loc = false;
        uint32_t pack_container = 0;
        uint64_t pack_offset = 0;
        uint64_t pack_size = 0;
    };
    std::vector<PendingTex> to_upload;
    to_upload.reserve(textures.size());
    constexpr size_t kMaxSharedEstimate = size_t(8) << 20;  // larger textures use dedicated blocks on GXM
    size_t active_shared_bytes = 0;
    size_t total_shared_bytes = 0;
    for (Texture2D* tex : textures) {
        if (!tex || tex->is_destroyed()) continue;
        if (tex->pack_source >= 0) {
            stats.textures_skipped_pack++;
            continue;
        }
        if (!tex->dirty && tex->tex) {
            stats.textures_already_ready++;
            continue;
        }
        bool is_subst = false;
        const size_t est = estimate_texture_gpu_bytes(tex, dev, &is_subst);
        const bool from_inactive = (active_textures.count(tex) == 0);
        uint32_t pack_container = 0;
        uint64_t pack_offset = 0;
        uint64_t pack_size = 0;
        const bool has_pack_loc =
            tex->source && !tex->source_loaded &&
            texture_subst::stored_location(tex->source.file->name(), tex->source.path_id, pack_container, pack_offset,
                                           &pack_size);
        stats.estimated_gpu_bytes += est;
        if (est < kMaxSharedEstimate) {
            total_shared_bytes += est;
            if (!from_inactive) active_shared_bytes += est;
        }
        // Record the whole queue before any memory check can stop the upload pass.
        tex->deferred_prewarm_scene = scope_scene_handle;
        to_upload.push_back({tex, est, is_subst, from_inactive, has_pack_loc, pack_container, pack_offset, pack_size});
    }

    if (!to_upload.empty()) {
        ensure_prewarm_reclaim_installed();
        // Prewarm active-scope textures before inactive-only speculative textures so active scene
        // assets always get priority within the fast-memory budget. Within each scope, sort
        // pack-backed textures by ascending (container, offset) so storage reads stream
        // sequentially instead of seeking randomly across textures.bin.
        std::stable_sort(to_upload.begin(), to_upload.end(), [](const PendingTex& a, const PendingTex& b) {
            if (a.from_inactive != b.from_inactive) return !a.from_inactive;
            if (a.has_pack_loc != b.has_pack_loc) return a.has_pack_loc;
            if (!a.has_pack_loc) return false;
            if (a.pack_container != b.pack_container) return a.pack_container < b.pack_container;
            return a.pack_offset < b.pack_offset;
        });
        std::vector<texture_subst::ReadSpan> pack_spans;
        pack_spans.reserve(to_upload.size());
        for (const PendingTex& item : to_upload) {
            if (item.has_pack_loc) pack_spans.push_back({item.pack_container, item.pack_offset, item.pack_size});
        }
        texture_subst::SequentialReadScope seq_reads(std::move(pack_spans));
        const size_t working_set_req = active_shared_bytes > 0 ? active_shared_bytes : total_shared_bytes;
        stats.working_set_reserved = dev->prewarm_texture_working_set(working_set_req);
        constexpr size_t kMinFreeCHeap = kScenePrewarmMinFreeCHeap;  // C-heap reserve above platform headroom floor
        for (const PendingTex& item : to_upload) {
            Texture2D* tex = item.tex;
            if (tex->is_destroyed() || tex->pack_source >= 0) continue;
            if (!dev->can_prewarm_textures(0, item.from_inactive)) break;
            if (!dev->can_prewarm_textures(item.est_bytes, item.from_inactive)) continue;
            const int64_t free_heap = g_c_heap_probe ? g_c_heap_probe() : platform::c_heap_free_bytes();
            if (free_heap >= 0) {
                if (size_t(free_heap) <= kMinFreeCHeap) break;
                size_t decode_cost = item.est_bytes * 2;
                if (!item.is_substituted) {
                    int w = 0, h = 0;
                    tex->sampled_size(w, h);
                    const size_t rgba_bytes = (w > 0 && h > 0) ? (size_t(w) * size_t(h) * 4) : 0;
                    decode_cost = std::max(item.est_bytes, rgba_bytes) + item.est_bytes;
                }
                if (size_t(free_heap) - kMinFreeCHeap < decode_cost) continue;
            }
            const bool had_tex = (tex->tex != nullptr) && !tex->dirty;
            const auto prev_origin = tex->upload_origin;
            if (!had_tex) tex->upload_origin = Texture2D::UploadOrigin::ScenePrewarm;
            if (tex->prewarm_gpu() && !had_tex) {
                stats.textures_uploaded++;
                tex->deferred_prewarm_scene = 0;
                tex->prewarm_scene_handle = scope_scene_handle;
                tex->prewarm_from_inactive = item.from_inactive;
            } else if (!had_tex) {
                tex->upload_origin = prev_origin;
            }
        }
    }

    stats.elapsed_ms = (platform::now() - t0) * 1000.0;
    if (stats.textures_uploaded > 0 || stats.working_set_reserved > 0) {
        RLOG("texture",
             "scene prewarm (handle %d): visited %zu object(s), uploaded %zu/%zu texture(s) "
             "(%zu ready, %zu pack-skipped, est %.2f MiB, reserved %.1f MiB) in %.1f ms",
             scope_scene_handle, stats.objects_visited, stats.textures_uploaded, stats.textures_found,
             stats.textures_already_ready, stats.textures_skipped_pack,
             double(stats.estimated_gpu_bytes) / (1024.0 * 1024.0),
             double(stats.working_set_reserved) / (1024.0 * 1024.0), stats.elapsed_ms);
#ifdef __vita__
        if (const char* ml = std::getenv("RADICAL_MEM_LOG"); ml && *ml && std::strcmp(ml, "0") != 0) {
            char tag[64];
            std::snprintf(tag, sizeof tag, "after prewarm handle=%d", scope_scene_handle);
            gfx::gxm::log_heap_layout(tag);
        }
#endif
    }
    return stats;
}

ScenePrewarmStats prewarm_scene_textures(int32_t scene_handle,
                                         const std::vector<GameObject*>* loaded_game_objects,
                                         const std::vector<Object*>* extra_roots) {
    if (!prewarm_enabled() || !device() || scene_handle <= 0) return {};
    const bool active_only = prewarm_active_only();
    std::vector<Object*> roots;
    {
        ObjectSnapshot gos = objects_of_class_raw(ClassID::GameObject);
        roots.reserve(gos.size() + (loaded_game_objects ? loaded_game_objects->size() : 0) +
                      (extra_roots ? extra_roots->size() : 0));
        for (Object* o : gos) {
            auto* go = static_cast<GameObject*>(o);
            if (!go || go->is_destroyed() || go->persistent_asset) continue;
            if (go->scene_handle == scene_handle) {
                if (!active_only || go->active_in_hierarchy()) roots.push_back(go);
            } else if (go->scene_handle == -1) {
                if (active_only && !go->active_in_hierarchy()) continue;
                // Persistent DontDestroyOnLoad world-space actors (non-UI Transform, not RectTransform)
                // such as a persistent player character or gameplay VFX often live in DontDestroyOnLoad
                // across scene loads and may be temporarily inactive during transitions. Prewarm only
                // their Animator clip keyframes so attack/action animations do not stall mid-frame on
                // first playback, while avoiding UI RectTransform hierarchies (closed menus/portraits)
                // and MonoBehaviour prefab graphs.
                const Transform* tr = go->transform();
                if (tr && tr->class_id == ClassID::RectTransform) continue;
                for (Component* c : go->components) {
                    if (c && !c->is_destroyed() && c->class_id == ClassID::Animator) roots.push_back(c);
                }
            }
        }
    }
    if (loaded_game_objects) {
        for (GameObject* go : *loaded_game_objects) {
            if (go && !go->is_destroyed() && (!active_only || go->active_in_hierarchy())) roots.push_back(go);
        }
    }
    if (extra_roots) {
        for (Object* o : *extra_roots) {
            if (o && !o->is_destroyed()) roots.push_back(o);
        }
    }
    // Include baked lightmap textures owned by this scene so first-draw lightmap uploads do not stall gameplay.
    for (const LightmapData& lm : lightmaps()) {
        if (lm.scene != scene_handle) continue;
        if (Texture2D* t = lm.color()) roots.push_back(t);
        if (Texture2D* t = lm.direction()) roots.push_back(t);
        if (Texture2D* t = lm.shadow_mask()) roots.push_back(t);
    }
    return prewarm_objects_textures(roots, scene_handle);
}

size_t reclaim_unused_prewarmed_textures(size_t bytes_needed) {
    gfx::Device* dev = device();
    if (!dev) return 0;
    struct Candidate {
        Texture2D* tex = nullptr;
        size_t bytes = 0;
        bool from_inactive = false;
        int32_t scene_handle = 0;
    };
    std::vector<Candidate> candidates;
    {
        ObjectSnapshot texs = objects_of_class_raw(ClassID::Texture2D);
        candidates.reserve(64);
        for (Object* o : texs) {
            auto* t = static_cast<Texture2D*>(o);
            if (!t || t->is_destroyed() || !t->tex || t->pack_source >= 0) continue;
            if (t->upload_origin != Texture2D::UploadOrigin::ScenePrewarm &&
                t->upload_origin != Texture2D::UploadOrigin::TilemapPrewarm)
                continue;
            if (!dev->texture_in_fast_memory(t->tex.get())) continue;
            if (dev->texture_ever_used(t->tex.get()) || dev->texture_fence(t->tex.get()) != 0 ||
                dev->texture_bound(t->tex.get()) || texture_pending_draw(t->tex.get()))
                continue;
            // Only evict textures that can cleanly reload on a future draw (either from their CPU
            // pixel copy or from their serialized/substituted asset source).
            if (t->pixels.empty() && !t->source) continue;
            const size_t b = dev->texture_memory(t->tex.get());
            candidates.push_back({t, b, t->prewarm_from_inactive, t->prewarm_scene_handle});
        }
    }
    if (candidates.empty()) return 0;
    // Evict inactive-only speculative textures first, largest first (frees contiguous multi-MiB
    // spans quickly), then older scene handles first.
    std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
        if (a.from_inactive != b.from_inactive) return a.from_inactive > b.from_inactive;
        if (a.bytes != b.bytes) return a.bytes > b.bytes;
        return a.scene_handle < b.scene_handle;
    });
    size_t freed = 0;
    size_t evicted = 0;
    for (const Candidate& c : candidates) {
        Texture2D* t = c.tex;
        t->tex.reset();
        t->dirty = true;
        t->upload_origin = Texture2D::UploadOrigin::Game;
        t->prewarm_from_inactive = false;
        t->prewarm_scene_handle = 0;
        if (t->pixels.empty() && t->source) {
            t->source_loaded = false;
            t->clear_stored();
            t->pixels_level = 0;
            t->pixels_have_mips = false;
        }
        freed += c.bytes;
        evicted++;
        if (bytes_needed > 0 && freed >= bytes_needed) break;
    }
    if (evicted > 0) {
        RLOG("texture", "reclaimed %zu unused prewarmed texture(s) (%.2f MiB; requested %.2f MiB)", evicted,
             double(freed) / (1024.0 * 1024.0), double(bytes_needed) / (1024.0 * 1024.0));
    }
    return freed;
}

size_t reclaim_cold_textures(size_t bytes_needed) {
    if (!cold_lru_evict_enabled()) return 0;
    gfx::Device* dev = device();
    if (!dev) return 0;
    const uint32_t idle_frames = cold_idle_frames();
    const uint32_t cur_frame = uint32_t(frame_number()) + 1u;
    if (cur_frame <= idle_frames) return 0;

    struct ColdCandidate {
        Texture2D* tex = nullptr;
        size_t bytes = 0;
        uint32_t last_used_frame = 0;
        int32_t instance_id = 0;
    };
    std::vector<ColdCandidate> candidates;
    {
        ObjectSnapshot texs = objects_of_class_raw(ClassID::Texture2D);
        candidates.reserve(64);
        for (Object* o : texs) {
            auto* t = static_cast<Texture2D*>(o);
            if (!t || t->is_destroyed() || !t->tex || t->dirty || t->pack_source >= 0) continue;
            // Strictly conservative: only non-readable, unmodified serialized/substituted assets
            // that can reload cleanly from disk (never runtime-created, SetPixels/Apply, LoadImage,
            // ReadPixels, font atlases, or RenderTextures).
            if (t->readable || !t->source || !t->source_loaded || !t->pixels.empty()) continue;
            if (t->last_used_frame == 0) continue;
            if (cur_frame < t->last_used_frame || cur_frame - t->last_used_frame < idle_frames) continue;
            if (!dev->texture_in_fast_memory(t->tex.get())) continue;
            if (texture_pending_draw(t->tex.get())) continue;
            // GPU-sync safety: only evict textures whose last GPU scene fence has already completed
            // so destroying `t->tex` frees CDRAM immediately without stalling on sceGxmFinish.
            const uint64_t fence = dev->texture_fence(t->tex.get());
            if (fence != 0 && !dev->fence_done(fence)) continue;
            const size_t b = dev->texture_memory(t->tex.get());
            candidates.push_back({t, b, t->last_used_frame, t->instance_id});
        }
    }
    if (candidates.empty()) return 0;

    // Evict oldest last_used_frame first; tie-break largest byte size first (reclaims multi-MiB
    // cutscene sheets before small sprites), then deterministic instance_id.
    std::sort(candidates.begin(), candidates.end(), [](const ColdCandidate& a, const ColdCandidate& b) {
        if (a.last_used_frame != b.last_used_frame) return a.last_used_frame < b.last_used_frame;
        if (a.bytes != b.bytes) return a.bytes > b.bytes;
        return a.instance_id < b.instance_id;
    });

    size_t freed = 0;
    size_t evicted = 0;
    for (const ColdCandidate& c : candidates) {
        Texture2D* t = c.tex;
        // ~GxmTexture() / ~D3DTexture() unbinds any stale device texture slots and (since the GPU
        // fence is already complete) immediately returns fast memory to the heap.
        t->tex.reset();
        t->dirty = true;
        t->source_loaded = false;
        t->clear_stored();
        t->pixels_level = 0;
        t->pixels_have_mips = false;
        t->upload_failed_frame = INT64_MIN;
        t->upload_origin = Texture2D::UploadOrigin::Game;
        t->prewarm_from_inactive = false;
        t->prewarm_scene_handle = 0;
        t->last_used_frame = 0;
        t->cold_evicted = true;
        freed += c.bytes;
        evicted++;
        if (bytes_needed > 0 && freed >= bytes_needed) break;
    }
    if (evicted > 0) {
        bump_texture_state_generation();
        g_cold_stats.evictions += evicted;
        g_cold_stats.bytes_reclaimed += freed;
        RLOG("texture",
             "reclaimed %zu cold texture(s) (%.2f MiB; requested %.2f MiB; total evicted %llu / %.2f MiB, "
             "re-uploaded %llu)",
             evicted, double(freed) / (1024.0 * 1024.0), double(bytes_needed) / (1024.0 * 1024.0),
             (unsigned long long)g_cold_stats.evictions,
             double(g_cold_stats.bytes_reclaimed) / (1024.0 * 1024.0),
             (unsigned long long)g_cold_stats.reuploads);
    }
    return freed;
}

void ensure_cold_texture_reclaim_installed() {
    if (g_cold_reclaim_installed) return;
    g_cold_reclaim_installed = true;
    gfx::set_cold_texture_reclaim_handler([](size_t bytes) { return reclaim_cold_textures(bytes); });
}

void ensure_prewarm_reclaim_installed() {
    if (!g_prewarm_reclaim_installed) {
        g_prewarm_reclaim_installed = true;
        gfx::set_prewarm_reclaim_handler([](size_t bytes) { return reclaim_unused_prewarmed_textures(bytes); });
    }
    ensure_cold_texture_reclaim_installed();
}

void note_cold_texture_reupload(const Texture2D& tex, const gfx::Texture* gpu_tex) {
    gfx::Device* dev = device();
    const size_t bytes = (dev && gpu_tex) ? dev->texture_memory(gpu_tex) : 0;
    g_cold_stats.reuploads++;
    g_cold_stats.bytes_reuploaded += bytes;
    if (g_cold_stats.reuploads <= 32 || (g_cold_stats.reuploads & 63u) == 0) {
        RLOG("texture", "re-uploaded cold-evicted texture '%s' (%dx%d, %.2f MiB; total re-uploads %llu)",
             tex.name.c_str(), tex.width, tex.height, double(bytes) / (1024.0 * 1024.0),
             (unsigned long long)g_cold_stats.reuploads);
    }
}

ColdTextureReclaimStats cold_texture_reclaim_stats() { return g_cold_stats; }

void set_prewarm_c_heap_probe_for_test(int64_t (*probe)()) { g_c_heap_probe = probe; }

void set_cold_lru_idle_frames_for_test(uint32_t frames) { g_cold_idle_frames_override = frames; }

void reset_cold_texture_reclaim_stats_for_test() { g_cold_stats = ColdTextureReclaimStats{}; }

}  // namespace radical::render
