// Scene-scoped texture and device working-set prewarming; see scene_prewarm.h.
#include "render/scene_prewarm.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_set>

#include "animation/data.h"
#include "assets/assets.h"
#include "assets/managed_fields.h"
#include "core/log.h"
#include "core/object.h"
#include "core/platform.h"
#include "core/profile.h"
#include "particles/particles.h"
#include "render/formats.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/sprite.h"
#include "render/texture_subst.h"
#include "render/tilemap.h"
#include "render/ui.h"
#include "scripting/managed.h"

namespace radical::render {

namespace {

int64_t (*g_c_heap_probe)() = nullptr;

bool prewarm_enabled() {
    if (const char* e = std::getenv("RADICAL_SCENE_PREWARM"); e && *e) {
        if (std::strcmp(e, "0") == 0 || std::strcmp(e, "off") == 0 || std::strcmp(e, "false") == 0) return false;
    }
    return true;
}

bool is_renderer_class(ClassID id) {
    switch (id) {
        case ClassID::Renderer:
        case ClassID::SpriteRenderer:
        case ClassID::MeshRenderer:
        case ClassID::TilemapRenderer:
        case ClassID::ParticleSystemRenderer:
        case ClassID::SpriteShapeRenderer:
        case ClassID::LineRenderer:
        case ClassID::TrailRenderer:
        case ClassID::SpriteMask:
            return true;
        default:
            return false;
    }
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

ScenePrewarmStats prewarm_objects_textures(const std::vector<Object*>& roots, int32_t scope_scene_handle) {
    ScenePrewarmStats stats;
    if (!prewarm_enabled()) return stats;
    gfx::Device* dev = device();
    if (!dev || roots.empty()) return stats;

    static profile::Counter* const prof_prewarm = profile::counter("render: scene_texture_prewarm");
    profile::Scope timed(prof_prewarm);
    const double t0 = platform::now();

    std::unordered_set<const Object*> visited;
    visited.reserve(roots.size() * 4 + 64);
    std::vector<Object*> queue;
    queue.reserve(roots.size() * 2 + 64);
    std::vector<Texture2D*> textures;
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
    auto is_full_scope = [&](const Object* o) -> bool {
        if (!o || o->is_destroyed()) return false;
        if (scope_scene_handle <= 0) return true;
        if (o->class_id == ClassID::GameObject) {
            const auto* go = static_cast<const GameObject*>(o);
            if (go->persistent_asset) return true;
            if (!go->active_in_hierarchy()) return false;
            return go->scene_handle == scope_scene_handle || root_set.count(go) != 0;
        }
        if (o->is_component()) {
            const auto* c = static_cast<const Component*>(o);
            if (!c->game_object) return true;
            if (c->game_object->is_destroyed()) return false;
            if (c->game_object->persistent_asset) return true;
            if (!c->game_object->active_in_hierarchy()) return false;
            return c->game_object->scene_handle == scope_scene_handle || root_set.count(c->game_object) != 0;
        }
        return true;
    };

    auto is_scene_inactive_go = [&](const Object* o) -> bool {
        if (!o || o->is_destroyed() || o->class_id != ClassID::GameObject) return false;
        const auto* go = static_cast<const GameObject*>(o);
        if (go->persistent_asset || go->active_in_hierarchy()) return false;
        return scope_scene_handle <= 0 || go->scene_handle == scope_scene_handle || root_set.count(go) != 0;
    };

    auto enqueue = [&](Object* o) {
        if (!is_full_scope(o)) return;
        if (visited.insert(o).second) queue.push_back(o);
    };

    // Enqueues an Animator/ParticleSystem/Tilemap component directly even when its owning scene
    // GameObject is currently inactive (e.g. a boss/enemy or pooled VFX child waiting for SetActive).
    auto enqueue_inactive_component = [&](Object* o) {
        if (!o || o->is_destroyed()) return;
        if (visited.insert(o).second) queue.push_back(o);
    };

    auto enqueue_sheet = [&](const PropertySheet& sheet) {
        for (const auto& [id, pv] : sheet.all()) {
            (void)id;
            if (Texture* t = pv.texture()) enqueue(t);
        }
    };

    for (Object* r : roots) {
        if (is_scene_inactive_go(r)) {
            auto* go = static_cast<GameObject*>(r);
            for (Component* c : go->components) {
                if (!c || c->is_destroyed()) continue;
                if (c->class_id == ClassID::Animator || c->class_id == ClassID::ParticleSystem ||
                    c->class_id == ClassID::ParticleSystemRenderer || c->class_id == ClassID::Tilemap ||
                    c->class_id == ClassID::TilemapRenderer) {
                    enqueue_inactive_component(c);
                }
            }
        } else {
            enqueue(r);
        }
    }

    size_t head = 0;
    while (head < queue.size()) {
        Object* o = queue[head++];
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
                textures.push_back(static_cast<Texture2D*>(o));
                break;
            }
            case ClassID::GameObject: {
                auto* go = static_cast<GameObject*>(o);
                for (Component* c : go->components) enqueue(c);
                if (Transform* tr = go->transform()) {
                    for (Transform* child : tr->children) {
                        if (child && !child->is_destroyed() && child->game_object) enqueue(child->game_object);
                    }
                }
                break;
            }
            case ClassID::Transform:
            case ClassID::RectTransform: {
                auto* tr = static_cast<Transform*>(o);
                if (tr->game_object) enqueue(tr->game_object);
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
                }
                break;
            }
            case ClassID::Animator: {
                auto* anim = static_cast<Animator*>(o);
                enqueue(anim->controller);
                break;
            }
            case ClassID::AnimatorController:
            case ClassID::AnimatorOverrideController: {
                auto* ctrl = static_cast<RuntimeAnimatorController*>(o);
                enqueue(ctrl->base_controller);
                for (AnimationClip* clip : ctrl->clips) enqueue(clip);
                for (const auto& [orig, ov] : ctrl->overrides) {
                    enqueue(orig);
                    enqueue(ov);
                }
                break;
            }
            case ClassID::AnimationClip: {
                auto* clip = static_cast<AnimationClip*>(o);
                if (!clip->data || clip->data->pptrs.empty()) break;
                const anim::ClipData& d = *clip->data;
                const size_t n = d.pptrs.size();
                for (size_t i = 0; i < n; i++) {
                    // Read already-resolved entries without mutating ClipData::pptr_resolved/pptr_ids.
                    Object* resolved = nullptr;
                    bool already_resolved = false;
                    {
                        std::lock_guard<std::mutex> lock(d.resolve_mutex);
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

        if (is_renderer_class(o->class_id)) {
            auto* r = static_cast<Renderer*>(o);
            const size_t sc = r->shared_material_count();
            for (size_t i = 0; i < sc; i++) enqueue(r->shared_material(i));
            const size_t mc = r->material_count();
            for (size_t i = 0; i < mc; i++) enqueue(r->active_material(i));
            if (const PropertySheet* pb = r->property_block_if_any()) enqueue_sheet(*pb);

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
    };
    std::vector<PendingTex> to_upload;
    to_upload.reserve(textures.size());
    constexpr size_t kMaxSharedEstimate = size_t(8) << 20;  // larger textures use dedicated blocks on GXM
    size_t shared_bytes = 0;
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
        stats.estimated_gpu_bytes += est;
        if (est < kMaxSharedEstimate) shared_bytes += est;
        to_upload.push_back({tex, est, is_subst});
    }

    if (!to_upload.empty()) {
        stats.working_set_reserved = dev->prewarm_texture_working_set(shared_bytes);
        constexpr size_t kMinFreeCHeap = size_t(24) << 20;  // C-heap reserve on fixed-heap targets (Vita)
        for (const PendingTex& item : to_upload) {
            Texture2D* tex = item.tex;
            if (tex->is_destroyed() || tex->pack_source >= 0) continue;
            if (!dev->can_prewarm_textures(0)) break;
            if (!dev->can_prewarm_textures(item.est_bytes)) continue;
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
            if (tex->gpu() && !had_tex) stats.textures_uploaded++;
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
    }
    return stats;
}

ScenePrewarmStats prewarm_scene_textures(int32_t scene_handle,
                                         const std::vector<GameObject*>* loaded_game_objects,
                                         const std::vector<Object*>* extra_roots) {
    if (!prewarm_enabled() || !device() || scene_handle <= 0) return {};
    std::vector<Object*> roots;
    {
        ObjectSnapshot gos = objects_of_class_raw(ClassID::GameObject);
        roots.reserve(gos.size() + (loaded_game_objects ? loaded_game_objects->size() : 0) +
                      (extra_roots ? extra_roots->size() : 0));
        for (Object* o : gos) {
            auto* go = static_cast<GameObject*>(o);
            if (go && !go->is_destroyed() && !go->persistent_asset && go->scene_handle == scene_handle)
                roots.push_back(go);
        }
    }
    if (loaded_game_objects) {
        for (GameObject* go : *loaded_game_objects) {
            if (go && !go->is_destroyed()) roots.push_back(go);
        }
    }
    if (extra_roots) {
        for (Object* o : *extra_roots) {
            if (o && !o->is_destroyed()) roots.push_back(o);
        }
    }
    return prewarm_objects_textures(roots, scene_handle);
}

void set_prewarm_c_heap_probe_for_test(int64_t (*probe)()) { g_c_heap_probe = probe; }

}  // namespace radical::render
