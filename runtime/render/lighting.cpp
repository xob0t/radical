// Unity's built-in forward lighting (render/lighting.h): the Light and RenderSettings objects, their loading, and
// which lights each renderer is drawn with.
#include "render/lighting.h"

#if defined(__vita__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <strings.h>
#include <type_traits>

#include "assets/assets.h"
#include "assets/settings.h"
#include "core/env_switch.h"
#include "core/log.h"
#include "core/platform.h"
#include "player/player.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/scene_internal.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"

namespace radical::render {

namespace {

namespace ser = serialize;
namespace u = serialize::unity;

// Never destroyed: objects may outlive static destruction at exit.
std::vector<Light*>& g_lights = *new std::vector<Light*>();                    // every live Light, in creation order
std::vector<RenderSettings*>& g_render_settings = *new std::vector<RenderSettings*>();  // every live one, load order
uint64_t g_lights_generation = 1;              // bumped when a light is made, destroyed, enabled/disabled, or mutated
std::atomic<bool> g_active_lights_need_resync{false};

bool light_live(const Light* l) {
    if (!l || l->is_destroyed() || l->destroying || l->persistent_asset || !l->enabled) return false;
    const GameObject* go = l->game_object;
    return go && !go->is_destroyed() && !go->destroying && !go->persistent_asset && go->active_in_hierarchy();
}

// O(1)-maintained index of live, enabled, active-in-hierarchy scene Lights.
// Updated via GameObject activity hooks, component attach/unlink hooks, Behaviour::enabled hooks,
// and Light teardown so gather() only iterates active lights instead of scanning inactive scene lights.
struct ActiveLightTable {
    platform::Mutex mutex;
    std::vector<Light*> entries;
    std::vector<Light*> sorted_cache;
    std::atomic<uint64_t> version{0};
    uint64_t sorted_version = ~uint64_t(0);

    bool remove_locked(Light* l) {
        if (!l || l->active_slot < 0) return false;
        const size_t idx = size_t(l->active_slot);
        l->active_slot = -1;
        if (idx < entries.size() && entries[idx] == l) {
            Light* last = entries.back();
            entries[idx] = last;
            if (last && last != l) last->active_slot = int32_t(idx);
            entries.pop_back();
            version.fetch_add(1, std::memory_order_release);
            return true;
        }
        return false;
    }

    bool sync_locked(Light* l) {
        if (!l) return false;
        if (!light_live(l)) return remove_locked(l);
        if (l->active_slot >= 0) return false;
        l->active_slot = int32_t(entries.size());
        entries.push_back(l);
        version.fetch_add(1, std::memory_order_release);
        return true;
    }

    bool sync(Light* l) {
        if (!l) return false;
        std::lock_guard<platform::Mutex> lock(mutex);
        return sync_locked(l);
    }

    bool remove(Light* l) {
        if (!l) return false;
        std::lock_guard<platform::Mutex> lock(mutex);
        return remove_locked(l);
    }

    void resync_all(const std::vector<Light*>& all_lights) {
        std::lock_guard<platform::Mutex> lock(mutex);
        for (Light* l : all_lights) sync_locked(l);
    }

    // Main-thread read: avoids mutex lock and sorting when membership version is unchanged.
    const std::vector<Light*>& sorted_snapshot() {
        const uint64_t v = version.load(std::memory_order_acquire);
        if (sorted_version == v) return sorted_cache;
        std::lock_guard<platform::Mutex> lock(mutex);
        const uint64_t v2 = version.load(std::memory_order_relaxed);
        if (sorted_version != v2) {
            sorted_cache = entries;
            std::sort(sorted_cache.begin(), sorted_cache.end(),
                      [](const Light* a, const Light* b) { return a->creation < b->creation; });
            sorted_version = v2;
        }
        return sorted_cache;
    }

    size_t size() {
        std::lock_guard<platform::Mutex> lock(mutex);
        return entries.size();
    }
};

ActiveLightTable& g_active_lights = *new ActiveLightTable();

void on_light_game_object_activity_changed(GameObject* go) {
    if (!go || !go->has_activity_observer(GameObject::kObserverLight)) return;
    bool changed = false;
    {
        std::lock_guard<platform::Mutex> lock(g_active_lights.mutex);
        for (Component* c : go->components) {
            if (c && c->class_id == ClassID::Light) {
                if (g_active_lights.sync_locked(static_cast<Light*>(c))) changed = true;
            }
        }
    }
    if (changed) g_lights_generation++;
}

void on_light_component_changed(Component* c) {
    if (!c || c->class_id != ClassID::Light) return;
    if (g_active_lights.sync(static_cast<Light*>(c))) g_lights_generation++;
}

void ensure_light_hooks() {
    static const bool installed = []() {
        add_game_object_activity_hook(on_light_game_object_activity_changed);
        add_component_attach_hook(on_light_component_changed);
        return true;
    }();
    (void)installed;
}

const LightTarget* g_target = nullptr;
const detail::SpriteBoundsCacheContext* g_sprite_bounds_ctx = nullptr;
uint64_t g_sprite_bounds_cache_hits = 0;
uint64_t g_object_lights_cache_hits = 0;

bool try_cached_sprite_world_bounds(const SpriteRenderer* sr, Vector3& center, Vector3& extents) {
    const detail::SpriteBoundsCacheContext* ctx = g_sprite_bounds_ctx;
    if (!ctx || !ctx->tcache || !sr || sr->has_custom_bounds) return false;
    const Sprite* sp = sr->sprite;
    const GameObject* go = sr->game_object;
    if (!sp || !go) return false;
    if (ui_transform_change_generation() != ctx->ui_tgen) return false;
    const bool tgen_changed = (transform_change_generation() != ctx->tgen);
    const SpriteRenderer::CullCache& cc = sr->cull_cache;
    const uint64_t gy_epoch = cull_graveyard_epoch();
    const uint64_t sb_epoch = detail::g_sprite_bounds_epoch.load(std::memory_order_relaxed);
    const bool fast_epoch = (cc.graveyard_epoch == gy_epoch);
    const Transform* t = nullptr;
    if (fast_epoch && cc.transform && cc.transform->game_object == go) {
        t = cc.transform;
    } else {
        t = go->transform();
        if (!t || cc.transform != t || cc.transform_creation != t->creation) return false;
    }
    const uint32_t slot = ctx->tcache->lookup_slot(t);
    if (slot == detail::TransformWorldCache::kInvalid) return false;
    const auto& he = ctx->tcache->hot[slot];
    if ((he.checked_stamp != ctx->cull_pass_stamp && he.checked_stamp != ctx->tcache->pass_stamp) ||
        he.world_ver != cc.world_ver)
        return false;
    if (tgen_changed && !ctx->tcache->chain_unchanged_since_cull(t, ctx->cull_pass_stamp)) return false;
    if (cc.sprite != sp) return false;
    const bool sprite_ok =
        (fast_epoch && cc.sprite_bounds_epoch == sb_epoch) ||
        (!sp->is_destroyed() && cc.sprite_creation == sp->creation && cc.sprite_bounds_ver == sp->bounds_ver);
    if (!sprite_ok) return false;
    const uint8_t flip_bits = uint8_t((sr->flip_x ? 1u : 0u) | (sr->flip_y ? 2u : 0u));
    if (cc.draw_mode != sr->draw_mode || cc.flip_bits != flip_bits) return false;
    if (sr->draw_mode != 0 && (cc.cached_size.x != sr->size.x || cc.cached_size.y != sr->size.y)) return false;
    center = cc.wc;
    extents = cc.we;
    ++g_sprite_bounds_cache_hits;
    return true;
}

bool try_cached_mesh_world_bounds(const MeshRenderer* mr, Vector3& center, Vector3& extents) {
    const detail::SpriteBoundsCacheContext* ctx = g_sprite_bounds_ctx;
    if (!ctx || !ctx->tcache || !mr || mr->has_custom_bounds) return false;
    if (ui_transform_change_generation() != ctx->ui_tgen) return false;
    const bool tgen_changed = (transform_change_generation() != ctx->tgen);
    const MeshRenderer::CullCache& cc = mr->cull_cache;
    if (!cc.valid || !cc.has_bounds || cc.mesh_is_dynamic) return false;
    if (cc.mesh_cull_epoch != mesh_cull_epoch()) return false;
    if (cc.cached_first_submesh != mr->first_submesh || cc.cached_batch_count != mr->batch_count ||
        cc.cached_batch_root_id != mr->batch_root_id)
        return false;
    if (!cc.tf_is_null) {
        const Transform* t = cc.render_tf;
        if (!t || cc.graveyard_epoch != cull_graveyard_epoch() || t->is_destroyed() || cc.tf_creation != t->creation)
            return false;
        if (mr->batch_count == 0 && (!mr->game_object || t->game_object != mr->game_object)) return false;
        // Fast path: cull_meshes already validated cc.(wc, we) under this tcache's current validation_token
        // (including cross-camera reuse where he.checked_stamp belongs to an earlier camera in the same pass).
        const uint64_t vtok = ctx->tcache->validation_token();
        const bool vtok_ok = (vtok != 0u && cc.validated_pass_stamp == vtok);
        if (tgen_changed || !vtok_ok) {
            const uint32_t slot = ctx->tcache->lookup_slot(t);
            if (slot == detail::TransformWorldCache::kInvalid) return false;
            const auto& he = ctx->tcache->hot[slot];
            if (he.world_ver != cc.world_ver) return false;
            if (!vtok_ok && he.checked_stamp != ctx->cull_pass_stamp && he.checked_stamp != ctx->tcache->pass_stamp)
                return false;
            if (tgen_changed && !ctx->tcache->chain_unchanged_since_cull(t, ctx->cull_pass_stamp, !vtok_ok))
                return false;
        }
    }
    center = cc.wc;
    extents = cc.we;
    return true;
}

uint64_t next_block_version() {
    // Disjoint from the renderer's constant-buffer versions: these only key the light patches of a draw plan.
    static uint64_t v = 1;
    return ++v;
}

float srgb_to_linear(float c) {
    if (c <= 0.04045f) return c / 12.92f;
    if (c < 1.0f) return std::pow((c + 0.055f) / 1.055f, 2.4f);
    return std::pow(c, 2.2f);
}

bool linear_space() { return assets::settings().active_color_space == 1; }

}  // namespace

// --- Light ---------------------------------------------------------------------------------------------------------

Light::Light() : Behaviour(ClassID::Light, DeferRegister{}) {
    ensure_light_hooks();
    register_object();
    g_lights.push_back(this);
    g_lights_generation++;
}

void Light::on_retire() {
    g_active_lights.remove(this);
    g_lights_generation++;
    Behaviour::on_retire();
}

Light::~Light() {
    destroying = true;
    destroyed = true;
    begin_destroy();
    if (!retired_) unlink_component();
    g_active_lights.remove(this);
    auto it = std::find(g_lights.begin(), g_lights.end(), this);
    if (it != g_lights.end()) g_lights.erase(it);
    g_lights_generation++;
}

Texture* Light::cookie() const {
    if (!cookie_id) return nullptr;
    auto* t = fast_object_cast<Texture>(find_object(cookie_id));
    return t && !t->is_destroyed() ? t : nullptr;
}

RenderSettings::RenderSettings() : Object(ClassID::RenderSettings, DeferRegister{}) {
    register_object();
    g_render_settings.push_back(this);
    g_lights_generation++;
}

void RenderSettings::on_retire() {
    g_lights_generation++;
    Object::on_retire();
}

RenderSettings::~RenderSettings() {
    auto it = std::find(g_render_settings.begin(), g_render_settings.end(), this);
    if (it != g_render_settings.end()) g_render_settings.erase(it);
    g_lights_generation++;
    begin_destroy();
}

void RenderSettings::changed() { g_lights_generation++; }

Material* RenderSettings::skybox() const {
    if (!skybox_id) return nullptr;
    auto* m = fast_object_cast<Material>(find_object(skybox_id));
    return m && !m->is_destroyed() ? m : nullptr;
}

RenderSettings& active_render_settings() {
    static RenderSettings* defaults = nullptr;
    const player::SceneRecord* active = player::find_scene(player::active_scene_handle());
    RenderSettings* last = nullptr;
    for (RenderSettings* rs : g_render_settings) {
        if (rs->is_destroyed()) continue;
        if (active && active->build_index >= 0 && rs->file == "level" + std::to_string(active->build_index)) return *rs;
        last = rs;
    }
    if (last) return *last;
    if (!defaults) {
        defaults = new RenderSettings();
        defaults->hide_flags = 61;
        // Not a scene's: never picked over one.
        g_render_settings.erase(std::find(g_render_settings.begin(), g_render_settings.end(), defaults));
    }
    return *defaults;
}

namespace {
int32_t g_pixel_light_override = -1;
}

int32_t pixel_light_count() {
    return g_pixel_light_override >= 0 ? g_pixel_light_override : std::max(0, assets::settings().pixel_light_count);
}

void set_pixel_light_count(int32_t n) {
    g_pixel_light_override = std::max(0, n);
    g_lights_generation++;
}

LightMode light_mode_of(const ShaderPass& pass) {
    if (pass.light_mode >= 0) return LightMode(pass.light_mode);
    LightMode m = LightMode::Unlit;
    for (const auto& t : pass.tags) {
        if (strcasecmp(t.first.c_str(), "LightMode") != 0) continue;
        const char* v = t.second.c_str();
        if (strcasecmp(v, "ForwardBase") == 0) m = LightMode::ForwardBase;
        else if (strcasecmp(v, "ForwardAdd") == 0) m = LightMode::ForwardAdd;
        else if (strcasecmp(v, "PrePassBase") == 0) m = LightMode::PrePassBase;
        else if (strcasecmp(v, "PrePassFinal") == 0) m = LightMode::PrePassFinal;
        else if (strcasecmp(v, "Always") == 0 || strcasecmp(v, "SRPDefaultUnlit") == 0) m = LightMode::Unlit;
        else m = LightMode::NotDrawn;
        break;
    }
    pass.light_mode = int8_t(m);
    return m;
}

const char* add_kind_keyword(AddKind k) {
    switch (k) {
        case AddKind::Directional: return "DIRECTIONAL";
        case AddKind::DirectionalCookie: return "DIRECTIONAL_COOKIE";
        case AddKind::PointCookieShadow:
        case AddKind::PointCookie: return "POINT_COOKIE";
        case AddKind::PointShadow:
        case AddKind::Point: return "POINT";
        case AddKind::Spot:
        case AddKind::SpotShadow:
        case AddKind::SpotCookie: return "SPOT";
        default: return "";
    }
}

// --- pure helpers --------------------------------------------------------------------------------------------------

float light_attenuation(float d2) {
    // Unity's LightAttenuateNormalized: the vertex lights' falloff, faded to zero over the last part of the range.
    if (!(d2 >= 0.0f)) return 0.0f;
    if (d2 > 1.0f) return 0.0f;
    float atten = 1.0f / (1.0f + 25.0f * d2);
    const float kFadeStart = 0.8f * 0.8f;
    if (d2 >= kFadeStart) atten *= 1.0f - (d2 - kFadeStart) / (1.0f - kFadeStart);
    return atten;
}

void SHPoly::add_ambient(const float rgb[3]) {
    for (int ch = 0; ch < 3; ch++) c[ch][0] += rgb[ch];
}

void SHPoly::add_directional(const Vector3& d, const float rgb[3]) {
    // max(0, t) ~ 1/4 + t/2 + (5/32)(3t^2 - 1) (Legendre to order 2), whose peak is 17/16: Unity's SH lights are scaled
    // by 16/17. With t = n.d and |n| = 1, t^2 written in the shader's basis (x^2 + y^2 = 1 - z^2).
    const float k = 16.0f / 17.0f;
    const float dx = d.x, dy = d.y, dz = d.z;
    const float xx_yy = dx * dx + dy * dy;
    // t^2 = xx_yy / 2 + z^2 (dz^2 - xx_yy / 2) + (dx^2 - dy^2) / 2 (x^2 - y^2) + 2 dx dy xy + 2 dy dz yz + 2 dz dx zx
    const float q = 15.0f / 32.0f;  // (5/32) * 3
    float poly[9];
    poly[0] = 0.25f - 5.0f / 32.0f + q * xx_yy * 0.5f;
    poly[1] = 0.5f * dx;
    poly[2] = 0.5f * dy;
    poly[3] = 0.5f * dz;
    poly[4] = q * 2.0f * dx * dy;
    poly[5] = q * 2.0f * dy * dz;
    poly[6] = q * (dz * dz - xx_yy * 0.5f);
    poly[7] = q * 2.0f * dz * dx;
    poly[8] = q * 0.5f * (dx * dx - dy * dy);
    for (int ch = 0; ch < 3; ch++)
        for (int i = 0; i < 9; i++) c[ch][i] += k * rgb[ch] * poly[i];
}

void SHPoly::add_unity_probe(const float sh[27]) {
    // Unity's SphericalHarmonicsL2 order: 0 const, 1 y, 2 z, 3 x, 4 xy, 5 yz, 6 (3z^2 - 1), 7 xz, 8 (x^2 - y^2).
    for (int ch = 0; ch < 3; ch++) {
        const float* s = sh + ch * 9;
        c[ch][0] += s[0] - s[6];
        c[ch][1] += s[3];
        c[ch][2] += s[1];
        c[ch][3] += s[2];
        c[ch][4] += s[4];
        c[ch][5] += s[5];
        c[ch][6] += 3.0f * s[6];
        c[ch][7] += s[7];
        c[ch][8] += s[8];
    }
}

void SHPoly::add_trilight(const float sky[3], const float equator[3], const float ground[3]) {
    // E(y) = equator + (sky - ground) / 2 y + ((sky + ground) / 2 - equator) y^2, with y^2 = (1 - z^2 - (x^2 - y^2)) / 2.
    for (int ch = 0; ch < 3; ch++) {
        const float a = equator[ch], b = (sky[ch] - ground[ch]) * 0.5f, q = (sky[ch] + ground[ch]) * 0.5f - equator[ch];
        c[ch][0] += a + q * 0.5f;
        c[ch][2] += b;
        c[ch][6] += -q * 0.5f;
        c[ch][8] += -q * 0.5f;
    }
}

void SHPoly::to_shader(float out[7][4]) const {
    for (int ch = 0; ch < 3; ch++) {
        out[ch][0] = c[ch][1];
        out[ch][1] = c[ch][2];
        out[ch][2] = c[ch][3];
        out[ch][3] = c[ch][0];
        out[3 + ch][0] = c[ch][4];
        out[3 + ch][1] = c[ch][5];
        out[3 + ch][2] = c[ch][6];
        out[3 + ch][3] = c[ch][7];
    }
    out[6][0] = c[0][8];
    out[6][1] = c[1][8];
    out[6][2] = c[2][8];
    out[6][3] = 1.0f;
}

float SHPoly::eval(int ch, const Vector3& n) const {
    const float* k = c[ch];
    return k[0] + k[1] * n.x + k[2] * n.y + k[3] * n.z + k[4] * n.x * n.y + k[5] * n.y * n.z + k[6] * n.z * n.z +
           k[7] * n.z * n.x + k[8] * (n.x * n.x - n.y * n.y);
}

Matrix4 spot_world_to_light(const Matrix4& light_world_to_local, float range, float spot_angle_deg,
                            Matrix4* projected) {
    const float half = std::clamp(spot_angle_deg, 1.0f, 179.0f) * 0.5f * 3.14159265358979f / 180.0f;
    const float slope = std::tan(half);
    const float inv_r = range > 0.0f ? 1.0f / range : 0.0f;
    Matrix4 p{};
    std::memset(p.m, 0, sizeof p.m);
    // The ForwardAdd shader samples distance from dot(xyz, xyz). Put the
    // cone factor in W so only the projected cookie coordinates depend on it.
    if (projected) {
        // Positive light-local X and Y project towards increasing cookie U and V.
        p.m[0] = p.m[5] = inv_r;
        p.m[10] = inv_r;
        p.m[11] = 2.0f * slope * inv_r;
        *projected = p * light_world_to_local;
    }
    // The analytic grid and Cg paths use a packed three-component coordinate
    // with an implicit W equal to Z.
    const float cot = 1.0f / slope;
    p.m[0] = 0.5f * cot * inv_r;   // (0, 0)
    p.m[5] = 0.5f * cot * inv_r;   // (1, 1)
    p.m[10] = inv_r;                // (2, 2)
    p.m[11] = inv_r;                // (3, 2): w = z / range
    return p * light_world_to_local;
}

Matrix4 directional_world_to_light(const Matrix4& light_world_to_local, float cookie_size_x, float cookie_size_y) {
    auto safe_inv = [](float s) -> float {
        const float inv = (std::isfinite(s) && s > 0.0f) ? (1.0f / s) : 0.1f;
        return std::isfinite(inv) ? inv : 0.1f;
    };
    const float inv_x = safe_inv(cookie_size_x);
    const float inv_y = (std::isfinite(cookie_size_y) && cookie_size_y > 0.0f) ? safe_inv(cookie_size_y) : inv_x;
    Matrix4 p = Matrix4::scale(inv_x, inv_y, 1.0f);
    p.m[12] = 0.5f;  // (0, 3): UV origin at light position
    p.m[13] = 0.5f;  // (1, 3): UV origin at light position
    return p * light_world_to_local;
}

void assign_lights(const LightCandidate* c, size_t n, int32_t pixel_count, LightAssignment& out, uint32_t max_add) {
    out.main = -1;
    out.pixel.clear();
    out.vertex.clear();
    out.sh.clear();
    // The base pass's light: the brightest directional light that may be per-pixel.
    // Unity's ForwardBase pass only supports DIRECTIONAL (never DIRECTIONAL_COOKIE), so directional
    // lights with cookies are excluded here and routed to ForwardAdd instead.
    float best = -1.0f;
    for (size_t i = 0; i < n; i++)
        if (c[i].type == Light::Directional && c[i].render_mode != Light::ForceVertex && !c[i].has_cookie &&
            c[i].importance > best) {
            best = c[i].importance;
            out.main = int32_t(i);
        }
    // The rest in Unity's order: Important (ForcePixel) first, then by brightness.
    // Avoid emulated TLS access on ARM for the usual short candidate list.
    uint32_t local[16];
    uint32_t* order = local;
    if (n > 16) {
        static thread_local std::vector<uint32_t> large;
        large.resize(n);
        order = large.data();
    }
    // Stable insertion sort, omitting the main light as we insert.
    auto before = [&](uint32_t a, uint32_t b) {
        const bool ia = c[a].render_mode == Light::ForcePixel, ib = c[b].render_mode == Light::ForcePixel;
        if (ia != ib) return ia;
        return c[a].importance > c[b].importance;
    };
    size_t count = 0;
    for (size_t i = 0; i < n; ++i) {
        if (int32_t(i) == out.main) continue;
        const uint32_t v = uint32_t(i);
        size_t j = count++;
        for (; j > 0 && before(v, order[j - 1]); j--) order[j] = order[j - 1];
        order[j] = v;
    }
    int32_t pixels = out.main >= 0 ? 1 : 0;
    for (size_t j = 0; j < count; ++j) {
        const LightCandidate& l = c[order[j]];
        const bool pixel = out.pixel.size() < max_add &&
                           (l.render_mode == Light::ForcePixel || (l.render_mode == Light::Auto && pixels < pixel_count));
        if (pixel) {
            out.pixel.push_back(l.index);
            pixels++;
        } else if (l.type == Light::Point && out.vertex.size() < 4) {
            out.vertex.push_back(l.index);
        } else {
            out.sh.push_back(l.index);
        }
    }
    if (out.main >= 0) out.main = int32_t(c[out.main].index);
}

// --- spot-cone culling and screen-space light scissor --------------------------------------------------------------

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoOverSqrt5 = 0.89442719099991588f;   // 2 / sqrt(5)
constexpr float kCapRadiusRatio = 0.47213595499957939f; // 2*sqrt(5) - 4
constexpr float kInvSqrt2 = 0.70710678118654752f;
constexpr int kScissorPadPx = 2;
constexpr int kMinSpriteSpotPixels = 16384;

struct ClipVert {
    float x, y, z, w;
};

struct PolyEdge {
    uint8_t a, b;
};

float spot_slope(float spot_angle_deg) {
    const float half = std::clamp(spot_angle_deg, 1.0f, 179.0f) * 0.5f * kPi / 180.0f;
    return std::tan(half);
}

// Intersect the cone side x = z*tan_h with the range boundary, then
// extend its tangent to z = R. Use the larger of the two axial sections
// (spherical distance for projected lights, packed coordinates for grids).
// At the cone side the squared radius is z^2 * (1 + min(tan_h^2, 1/4)).
void build_spot_hull(const Vector3& apex, const Vector3& right, const Vector3& up, const Vector3& fwd,
                     float range, float tan_h, Vector3 out[9]) {
    const float r_pad = range * 1.001f;
    float axial = kTwoOverSqrt5, cap = kCapRadiusRatio;
#ifndef __vita__
    if (tan_h < 0.5f) {
        const float d = std::sqrt(1.0f + tan_h * tan_h);
        axial = 1.0f / d;
        cap = 1.0f / (1.0f + d);
    }
#endif
    const float z1 = axial * r_pad;
    const float r1 = z1 * tan_h;
    const float z2 = r_pad;
    const float r2 = cap * r_pad * tan_h;

    out[0] = apex;
    auto pt = [&](float sx, float sy, float sz) -> Vector3 {
        return {apex.x + right.x * sx + up.x * sy + fwd.x * sz,
                apex.y + right.y * sx + up.y * sy + fwd.y * sz,
                apex.z + right.z * sx + up.z * sy + fwd.z * sz};
    };
    out[1] = pt(-r1, -r1, z1);
    out[2] = pt(+r1, -r1, z1);
    out[3] = pt(+r1, +r1, z1);
    out[4] = pt(-r1, +r1, z1);
    out[5] = pt(-r2, -r2, z2);
    out[6] = pt(+r2, -r2, z2);
    out[7] = pt(+r2, +r2, z2);
    out[8] = pt(-r2, +r2, z2);
}

inline ClipVert mul_mat4_pt(const Matrix4& m, const Vector3& p) {
    return {
        m.at(0, 0) * p.x + m.at(0, 1) * p.y + m.at(0, 2) * p.z + m.at(0, 3),
        m.at(1, 0) * p.x + m.at(1, 1) * p.y + m.at(1, 2) * p.z + m.at(1, 3),
        m.at(2, 0) * p.x + m.at(2, 1) * p.y + m.at(2, 2) * p.z + m.at(2, 3),
        m.at(3, 0) * p.x + m.at(3, 1) * p.y + m.at(3, 2) * p.z + m.at(3, 3),
    };
}

// Clips a convex polyhedron in GPU clip space (reversed-Z: near is z = w, far is z = 0, visible is 0 <= z <= w)
// against the near half-space (w - z >= 0) and projects its conservative screen-space rect clamped to `viewport`.
LightScissorResult project_clip_polyhedron(const ClipVert* verts, size_t vcount, const PolyEdge* edges, size_t ecount,
                                           const gfx::Viewport& viewport, int target_w, int target_h) {
    LightScissorResult res;
    if (viewport.width <= 0 || viewport.height <= 0 || target_w <= 0 || target_h <= 0) {
        res.kind = LightScissorKind::Full;
        return res;
    }
    const int vx0 = std::max(0, viewport.x);
    const int vy0 = std::max(0, viewport.y);
    const int vx1 = std::min(target_w, viewport.x + viewport.width);
    const int vy1 = std::min(target_h, viewport.y + viewport.height);
    if (vx1 <= vx0 || vy1 <= vy0) {
        res.kind = LightScissorKind::Empty;
        return res;
    }

    float d_near[16];
    bool any_in_near = false;
    for (size_t i = 0; i < vcount; i++) {
        const ClipVert& c = verts[i];
        if (!std::isfinite(c.x) || !std::isfinite(c.y) || !std::isfinite(c.z) || !std::isfinite(c.w)) {
            res.kind = LightScissorKind::Full;
            return res;
        }
        d_near[i] = c.w - c.z;
        if (d_near[i] >= 0.0f) any_in_near = true;
    }
    if (!any_in_near) {
        res.kind = LightScissorKind::Empty;
        return res;
    }

    ClipVert clipped[32];
    size_t n_clipped = 0;
    for (size_t i = 0; i < vcount; i++) {
        if (d_near[i] >= 0.0f) clipped[n_clipped++] = verts[i];
    }
    for (size_t i = 0; i < ecount; i++) {
        const float da = d_near[edges[i].a];
        const float db = d_near[edges[i].b];
        if ((da < 0.0f) != (db < 0.0f)) {
            const float denom = da - db;
            if (std::fabs(denom) <= 1e-12f) {
                res.kind = LightScissorKind::Full;
                return res;
            }
            const float t = da / denom;
            const ClipVert& a = verts[edges[i].a];
            const ClipVert& b = verts[edges[i].b];
            clipped[n_clipped++] = {
                a.x + (b.x - a.x) * t,
                a.y + (b.y - a.y) * t,
                a.z + (b.z - a.z) * t,
                a.w + (b.w - a.w) * t,
            };
        }
    }
    if (n_clipped == 0) {
        res.kind = LightScissorKind::Empty;
        return res;
    }

    bool any_in_far = false;
    float min_nx = 1e30f, max_nx = -1e30f, min_ny = 1e30f, max_ny = -1e30f;
    for (size_t i = 0; i < n_clipped; i++) {
        const ClipVert& c = clipped[i];
        if (!(c.w > 1e-4f)) {
            res.kind = LightScissorKind::Full;
            return res;
        }
        if (c.z >= 0.0f) any_in_far = true;
        const float inv_w = 1.0f / c.w;
        const float nx = c.x * inv_w;
        const float ny = c.y * inv_w;
        if (!std::isfinite(nx) || !std::isfinite(ny)) {
            res.kind = LightScissorKind::Full;
            return res;
        }
        min_nx = std::min(min_nx, nx);
        max_nx = std::max(max_nx, nx);
        min_ny = std::min(min_ny, ny);
        max_ny = std::max(max_ny, ny);
    }
    if (!any_in_far) {
        res.kind = LightScissorKind::Empty;
        return res;
    }

    // Device window coordinates (origin top-left, y-down): NDC x [-1, 1] -> [vp.x, vp.x + vp.width],
    // NDC y [+1, -1] -> [vp.y, vp.y + vp.height].
    const float vpx = float(viewport.x), vpy = float(viewport.y);
    const float vpw = float(viewport.width), vph = float(viewport.height);
    const float wx0 = vpx + (min_nx * 0.5f + 0.5f) * vpw;
    const float wx1 = vpx + (max_nx * 0.5f + 0.5f) * vpw;
    const float wy0 = vpy + (0.5f - max_ny * 0.5f) * vph;
    const float wy1 = vpy + (0.5f - min_ny * 0.5f) * vph;
    if (!std::isfinite(wx0) || !std::isfinite(wx1) || !std::isfinite(wy0) || !std::isfinite(wy1)) {
        res.kind = LightScissorKind::Full;
        return res;
    }

    const auto clamp_i = [](float v, int lo, int hi) -> int {
        if (v <= float(lo)) return lo;
        if (v >= float(hi)) return hi;
        return int(v);
    };
    const int sx0 = clamp_i(std::floor(wx0) - float(kScissorPadPx), vx0, vx1);
    const int sy0 = clamp_i(std::floor(wy0) - float(kScissorPadPx), vy0, vy1);
    const int sx1 = clamp_i(std::ceil(wx1) + float(kScissorPadPx), vx0, vx1);
    const int sy1 = clamp_i(std::ceil(wy1) + float(kScissorPadPx), vy0, vy1);
    if (sx1 <= sx0 || sy1 <= sy0) {
        res.kind = LightScissorKind::Empty;
        return res;
    }
    if (sx0 <= vx0 && sy0 <= vy0 && sx1 >= vx1 && sy1 >= vy1) {
        res.kind = LightScissorKind::Full;
        return res;
    }
    res.kind = LightScissorKind::Clipped;
    res.rect = {sx0, sy0, sx1 - sx0, sy1 - sy0};
    return res;
}

int g_sprite_spot_override = -1;
int g_sprite_onepass_override = -1;

}  // namespace

void set_sprite_spot_scissor_for_test(int mode) { g_sprite_spot_override = mode; }

bool sprite_spot_scissor_enabled() {
    if (g_sprite_spot_override >= 0) return g_sprite_spot_override != 0;
#ifdef __vita__
    static const bool on = env_switch("RADICAL_SPRITE_SPOT_SCISSOR", false);
    return on;
#else
    return false;
#endif
}

bool light_scissor_enabled() {
    static int on = -1;
    if (on < 0) {
        on = env_switch("RADICAL_LIGHT_SCISSOR", true);
        if (!on) RLOG("render", "ForwardAdd light scissor off (RADICAL_LIGHT_SCISSOR=0)");
    }
    return on != 0;
}

void set_sprite_onepass_lights_for_test(int mode) { g_sprite_onepass_override = mode; }

bool sprite_onepass_lights_enabled() {
    if (g_sprite_onepass_override >= 0) return g_sprite_onepass_override != 0;
    static int on = -1;
    if (on < 0) {
#ifdef __vita__
        constexpr bool kDefault = true;
#else
        constexpr bool kDefault = false;
#endif
        on = env_switch("RADICAL_SPRITE_ONEPASS_LIGHTS", kDefault);
        if (on != int(kDefault))
            RLOG("render", "single-pass sprite lights %s (RADICAL_SPRITE_ONEPASS_LIGHTS=%d)", on ? "on" : "off", on);
    }
    return on != 0;
}

namespace {

float sample_spot(const Vector3& apex, const Vector3& right, const Vector3& up, const Vector3& fwd,
                  float slope, const Vector3& p) {
    const Vector3 d{p.x - apex.x, p.y - apex.y, p.z - apex.z};
    const float z = d.x * fwd.x + d.y * fwd.y + d.z * fwd.z;
    if (z <= 0.0f) return 0.0f;
    const float max_r = z * slope;
    if (max_r <= 1e-6f) return 0.0f;
    const float x = d.x * right.x + d.y * right.y + d.z * right.z;
    const float y = d.x * up.x + d.y * up.y + d.z * up.z;
    const float r = std::sqrt(x * x + y * y) / max_r;
    if (r >= 1.0f) return 0.0f;
    const float a = std::clamp((1.0f - r) * 2.0f, 0.0f, 1.0f);
    return a * a * (3.0f - 2.0f * a);
}

// The cone stays fixed for a gathered light. Many renderers test their own bounds against it.
struct SpotCone {
    float slope = 0;
    Vector3 lo{}, hi{};

    void prepare(const Vector3& apex, const Vector3& right, const Vector3& up, const Vector3& fwd,
                 float range, float angle) {
        slope = spot_slope(angle);
        Vector3 hull[9];
        build_spot_hull(apex, right, up, fwd, range, slope, hull);
        lo = hi = hull[0];
        for (int i = 1; i < 9; i++) {
            lo.x = std::min(lo.x, hull[i].x);
            lo.y = std::min(lo.y, hull[i].y);
            lo.z = std::min(lo.z, hull[i].z);
            hi.x = std::max(hi.x, hull[i].x);
            hi.y = std::max(hi.y, hull[i].y);
            hi.z = std::max(hi.z, hull[i].z);
        }
    }
};

bool intersects_spot(SpotCone& cone, const Vector3& apex, const Vector3& right, const Vector3& up, const Vector3& fwd,
                     float range, float spot_angle_deg, bool square_cookie, const Vector3& box_center,
                     const Vector3& box_extents) {
    if (!(range > 0.0f)) return false;
    if (!std::isfinite(spot_angle_deg)) return true;
    const Vector3 ext{std::fabs(box_extents.x), std::fabs(box_extents.y), std::fabs(box_extents.z)};
    const Vector3 d{box_center.x - apex.x, box_center.y - apex.y, box_center.z - apex.z};

    // 1. Axial slab [0, range] along fwd.
    const float s = d.x * fwd.x + d.y * fwd.y + d.z * fwd.z;
    const float reach = std::fabs(ext.x * fwd.x) + std::fabs(ext.y * fwd.y) + std::fabs(ext.z * fwd.z);
    if (s + reach <= 0.0f) return false;
    if (s - reach >= range * 1.001f) return false;

    // Every finite angle clamps to a strictly positive slope. Skip setup until a box reaches the slab.
    if (cone.slope == 0) cone.prepare(apex, right, up, fwd, range, spot_angle_deg);
    const float tan_h = cone.slope * 1.0005f + 1e-5f;

    auto separated_by_dir = [&](const Vector3& u) -> bool {
        // Outward normal to the cone boundary along orthogonal unit direction `u`: n = u - tan_h * fwd.
        // Every point in the cone satisfies n . (p - apex) <= 0.
        const float nx = u.x - tan_h * fwd.x;
        const float ny = u.y - tan_h * fwd.y;
        const float nz = u.z - tan_h * fwd.z;
        const float dist = d.x * nx + d.y * ny + d.z * nz;
        const float r = std::fabs(ext.x * nx) + std::fabs(ext.y * ny) + std::fabs(ext.z * nz);
        return dist - r > 0.0f;
    };

    // 2. Four frustum side planes (exact for both square cookies and circular cones).
    if (separated_by_dir(right)) return false;
    if (separated_by_dir({-right.x, -right.y, -right.z})) return false;
    if (separated_by_dir(up)) return false;
    if (separated_by_dir({-up.x, -up.y, -up.z})) return false;

    if (!square_cookie) {
        // 3. Four 45-degree diagonal tangent planes (octagonal circumscribing bound for circular cones).
        if (separated_by_dir({(right.x + up.x) * kInvSqrt2, (right.y + up.y) * kInvSqrt2,
                              (right.z + up.z) * kInvSqrt2}))
            return false;
        if (separated_by_dir({(right.x - up.x) * kInvSqrt2, (right.y - up.y) * kInvSqrt2,
                              (right.z - up.z) * kInvSqrt2}))
            return false;
        if (separated_by_dir({(-right.x + up.x) * kInvSqrt2, (-right.y + up.y) * kInvSqrt2,
                              (-right.z + up.z) * kInvSqrt2}))
            return false;
        if (separated_by_dir({(-right.x - up.x) * kInvSqrt2, (-right.y - up.y) * kInvSqrt2,
                              (-right.z - up.z) * kInvSqrt2}))
            return false;

        // 4. Tangent plane aimed toward the AABB centre perpendicular to fwd.
        const Vector3 vp{d.x - s * fwd.x, d.y - s * fwd.y, d.z - s * fwd.z};
        const float vp2 = vp.x * vp.x + vp.y * vp.y + vp.z * vp.z;
        if (vp2 > 1e-12f) {
            const float inv = 1.0f / std::sqrt(vp2);
            if (separated_by_dir({vp.x * inv, vp.y * inv, vp.z * inv})) return false;
        }

        // 5. Tangent plane aimed toward the closest point of the AABB to the apex.
        const Vector3 cl{
            std::clamp(apex.x, box_center.x - ext.x, box_center.x + ext.x) - apex.x,
            std::clamp(apex.y, box_center.y - ext.y, box_center.y + ext.y) - apex.y,
            std::clamp(apex.z, box_center.z - ext.z, box_center.z + ext.z) - apex.z,
        };
        const float cs = cl.x * fwd.x + cl.y * fwd.y + cl.z * fwd.z;
        const Vector3 cp{cl.x - cs * fwd.x, cl.y - cs * fwd.y, cl.z - cs * fwd.z};
        const float cp2 = cp.x * cp.x + cp.y * cp.y + cp.z * cp.z;
        if (cp2 > 1e-12f) {
            const float inv = 1.0f / std::sqrt(cp2);
            if (separated_by_dir({cp.x * inv, cp.y * inv, cp.z * inv})) return false;
        }
    }

    // 6. Conservative world-space AABB of the illuminated hull.
    const Vector3& hmin = cone.lo;
    const Vector3& hmax = cone.hi;
    if (box_center.x + ext.x < hmin.x || box_center.x - ext.x > hmax.x ||
        box_center.y + ext.y < hmin.y || box_center.y - ext.y > hmax.y ||
        box_center.z + ext.z < hmin.z || box_center.z - ext.z > hmax.z)
        return false;

    return true;
}

}  // namespace

float spot_cookie_at(const Vector3& apex, const Vector3& right, const Vector3& up, const Vector3& fwd,
                     float spot_angle_deg, const Vector3& p) {
    if (!std::isfinite(spot_angle_deg)) return 0.0f;
    return sample_spot(apex, right, up, fwd, spot_slope(spot_angle_deg), p);
}

bool spot_cone_intersects_aabb(const Vector3& apex, const Vector3& right, const Vector3& up, const Vector3& fwd,
                               float range, float spot_angle_deg, bool square_cookie, const Vector3& box_center,
                               const Vector3& box_extents) {
    SpotCone cone;
    return intersects_spot(cone, apex, right, up, fwd, range, spot_angle_deg, square_cookie, box_center, box_extents);
}

LightScissorResult project_point_light_scissor(const Vector3& world_pos, float range, const Matrix4& view,
                                               const Matrix4& proj_gpu, const gfx::Viewport& viewport, int target_w,
                                               int target_h) {
    if (!(range > 0.0f)) return {LightScissorKind::Empty, {}};
    // View-aligned bounding box of the world-space sphere (exact for any affine view matrix, including scale/shear).
    const Vector3 vc = view.point(world_pos);
    const float r = range * 1.001f;
    const float ex = r * std::sqrt(view.at(0, 0) * view.at(0, 0) + view.at(0, 1) * view.at(0, 1) +
                                   view.at(0, 2) * view.at(0, 2));
    const float ey = r * std::sqrt(view.at(1, 0) * view.at(1, 0) + view.at(1, 1) * view.at(1, 1) +
                                   view.at(1, 2) * view.at(1, 2));
    const float ez = r * std::sqrt(view.at(2, 0) * view.at(2, 0) + view.at(2, 1) * view.at(2, 1) +
                                   view.at(2, 2) * view.at(2, 2));

    ClipVert cv[8];
    for (int i = 0; i < 8; i++) {
        const Vector3 p{vc.x + ((i & 1) ? ex : -ex), vc.y + ((i & 2) ? ey : -ey), vc.z + ((i & 4) ? ez : -ez)};
        cv[i] = mul_mat4_pt(proj_gpu, p);
    }
    static constexpr PolyEdge kBoxEdges[12] = {
        {0, 1}, {2, 3}, {4, 5}, {6, 7},
        {0, 2}, {1, 3}, {4, 6}, {5, 7},
        {0, 4}, {1, 5}, {2, 6}, {3, 7},
    };
    return project_clip_polyhedron(cv, 8, kBoxEdges, 12, viewport, target_w, target_h);
}

LightScissorResult project_spot_light_scissor(const Vector3& apex, const Vector3& right, const Vector3& up,
                                              const Vector3& fwd, float range, float spot_angle_deg,
                                              const Matrix4& vp, const gfx::Viewport& viewport, int target_w,
                                              int target_h) {
    if (!(range > 0.0f)) return {LightScissorKind::Empty, {}};
    if (!std::isfinite(spot_angle_deg)) return {LightScissorKind::Full, {}};
    Vector3 hull[9];
    build_spot_hull(apex, right, up, fwd, range, spot_slope(spot_angle_deg), hull);
    ClipVert cv[9];
    for (int i = 0; i < 9; i++) cv[i] = mul_mat4_pt(vp, hull[i]);
    static constexpr PolyEdge kSpotEdges[16] = {
        {0, 1}, {0, 2}, {0, 3}, {0, 4},
        {1, 2}, {2, 3}, {3, 4}, {4, 1},
        {1, 5}, {2, 6}, {3, 7}, {4, 8},
        {5, 6}, {6, 7}, {7, 8}, {8, 5},
    };
    return project_clip_polyhedron(cv, 9, kSpotEdges, 16, viewport, target_w, target_h);
}

bool sprite_spot_plane(const SpriteRenderer& sr, const Matrix4& world, const Matrix4& vp,
                       const gfx::Viewport& viewport, int target_w, int target_h, SpriteSpotPlane& out,
                       SpritePlaneLimit limit) {
    // Keep perspective, oblique projections, tilted sprites, generated geometry and uncertain bounds on
    // the original volume scissor. A sprite's culling bounds include artificial Z thickness, so use the
    // vertices that the plain sprite actually submits, with the same CPU flip.
    const Sprite* sp = sr.sprite;
    if (!sp || sp->is_destroyed() || sr.draw_mode || sr.has_custom_bounds) return false;
    const Sprite::MeshView dm = sp->draw_mesh();
    if (dm.vertex_count < 3 || dm.vertex_count > static_cast<unsigned>(limit) ||
        (limit == SpritePlaneLimit::QuadGrid && (dm.vertex_count != 4 || dm.index_count != 6)) ||
        viewport.x < 0 || viewport.y < 0 ||
        viewport.width <= 0 || viewport.height <= 0 || target_w <= 0 || target_h <= 0 || target_w > 16384 || target_h > 16384 ||
        viewport.width > target_w - viewport.x || viewport.height > target_h - viewport.y)
        return false;
    for (float f : world.m)
        if (!std::isfinite(f)) return false;
    for (float f : vp.m)
        if (!std::isfinite(f)) return false;
    if (world.m[2] || world.m[6] || world.m[3] || world.m[7] || world.m[11] || world.m[15] != 1 ||
        vp.m[1] || vp.m[2] || vp.m[3] || vp.m[4] || vp.m[6] || vp.m[7] || vp.m[8] || vp.m[9] ||
        vp.m[11] || vp.m[15] != 1 || !vp.m[0] || !vp.m[5] || !vp.m[10] || !world.m[10] ||
        world.m[0] * world.m[5] == world.m[1] * world.m[4])
        return false;
    const float z = world.m[14];
    const float depth = vp.m[10] * z + vp.m[14];
    if (!(depth > 0 && depth < 1)) return false;
    for (int i = 0; i < 2; i++)
        out.magnitude[i] = (1 + std::fabs(vp.at(i, 3))) / std::fabs(vp.at(i, i));
    float left = 1, right = -1, bottom = 1, top = -1;
    auto eval_pt = [&](Vector3 p) -> bool {
        if (sr.flip_x) p.x = -p.x;
        if (sr.flip_y) p.y = -p.y;
        // Reject large cancelling terms where the shader's separate VP / MVP paths could consume the
        // two-pixel rounding guard. Even at 16K, 64 NDC units times 8 float epsilons is half a pixel.
        for (int i = 0; i < 2; i++) {
            const float mag = std::fabs(world.at(i, 0) * p.x) + std::fabs(world.at(i, 1) * p.y) +
                              std::fabs(world.at(i, 3));
            if (!(mag * std::fabs(vp.at(i, i)) + std::fabs(vp.at(i, 3)) < 64)) return false;
            out.magnitude[i] = std::max(out.magnitude[i], mag);
        }
        const Vector3 q = world.point(p);
        const float x = vp.m[0] * q.x + vp.m[12], y = vp.m[5] * q.y + vp.m[13];
        if (!std::isfinite(x) || !std::isfinite(y)) return false;
        left = std::min(left, x);
        right = std::max(right, x);
        bottom = std::min(bottom, y);
        top = std::max(top, y);
        return true;
    };
    const Sprite::PlanarBounds& pb = sp->planar_bounds_;
    if (dm.vertex_count > 4 && world.m[1] == 0.0f && world.m[4] == 0.0f &&
        !sp->simplified_quad && pb.valid && pb.bounds_ver == sp->bounds_ver &&
        pb.vertex_count == dm.vertex_count) {
        if (!pb.planar_z0) return false;
        const Vector3 corners[4] = {
            {pb.min_x, pb.min_y, 0.0f},
            {pb.max_x, pb.min_y, 0.0f},
            {pb.max_x, pb.max_y, 0.0f},
            {pb.min_x, pb.max_y, 0.0f},
        };
        for (const Vector3& c : corners)
            if (!eval_pt(c)) return false;
    } else {
        for (uint32_t vi = 0; vi < dm.vertex_count; ++vi) {
            const Vector3& p = dm.positions[vi];
            if (p.z != 0) return false;
            if (!eval_pt(p)) return false;
        }
    }
    // Reject disjoint bounds before the rounding pad can turn a viewport edge into a visible strip.
    if (left >= right || bottom >= top || left >= 1 || right <= -1 || bottom >= 1 || top <= -1) return false;
    const float w = viewport.width * 0.5f, h = viewport.height * 0.5f;
    const int x0 = std::max(0, int(std::floor((1 + left) * w)) - kScissorPadPx);
    const int y0 = std::max(0, int(std::floor((1 - top) * h)) - kScissorPadPx);
    const int x1 = std::min(viewport.width, int(std::ceil((1 + right) * w)) + kScissorPadPx);
    const int y1 = std::min(viewport.height, int(std::ceil((1 - bottom) * h)) + kScissorPadPx);
    // Avoid another draw and texture sample on small footprints.
    if ((x1 - x0) * (y1 - y0) < kMinSpriteSpotPixels) return false;
    out.visible = {viewport.x + x0, viewport.y + y0, x1 - x0, y1 - y0};
    out.lo = {(x0 / w - 1 - vp.m[12]) / vp.m[0], (1 - y0 / h - vp.m[13]) / vp.m[5], z};
    out.hi = {(x1 / w - 1 - vp.m[12]) / vp.m[0], (1 - y1 / h - vp.m[13]) / vp.m[5], z};
    return true;
}

bool light_grid_cell_bounds(const Vector3& origin, const Vector3& du, const Vector3& dv, int w, int h,
                            const float m[16], bool spot, LightGridBounds& out) {
    out = {1, 0, 1, 0};
    if (w <= 0 || h <= 0) return false;
    auto full = [&]() {
        out = {0, w - 1, 0, h - 1};
        return true;
    };
    if (!m) return full();
    auto finite3 = [](const Vector3& v) {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    };
    if (!finite3(origin) || !finite3(du) || !finite3(dv)) return full();
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 3; ++row) {
            if (!std::isfinite(m[col * 4 + row])) return full();
        }
    }

    struct D3 {
        double x, y, z;
    };
    auto dot3 = [](D3 p, D3 q) { return p.x * q.x + p.y * q.y + p.z * q.z; };
    auto xform_pt = [&](const Vector3& p) -> D3 {
        return {
            double(m[0]) * p.x + double(m[4]) * p.y + double(m[8]) * p.z + double(m[12]),
            double(m[1]) * p.x + double(m[5]) * p.y + double(m[9]) * p.z + double(m[13]),
            double(m[2]) * p.x + double(m[6]) * p.y + double(m[10]) * p.z + double(m[14]),
        };
    };
    auto xform_vec = [&](const Vector3& v) -> D3 {
        return {
            double(m[0]) * v.x + double(m[4]) * v.y + double(m[8]) * v.z,
            double(m[1]) * v.x + double(m[5]) * v.y + double(m[9]) * v.z,
            double(m[2]) * v.x + double(m[6]) * v.y + double(m[10]) * v.z,
        };
    };

    const D3 c = xform_pt(origin);
    const D3 a = xform_vec(du);
    const D3 b = xform_vec(dv);

    // Conservative upper bound on float-vs-double light-space coordinate error across all grid cells.
    const double wm1 = double(w - 1);
    const double hm1 = double(h - 1);
    const double max_x = std::fabs(double(origin.x)) + std::fabs(double(du.x)) * wm1 + std::fabs(double(dv.x)) * hm1;
    const double max_y = std::fabs(double(origin.y)) + std::fabs(double(du.y)) * wm1 + std::fabs(double(dv.y)) * hm1;
    const double max_z = std::fabs(double(origin.z)) + std::fabs(double(du.z)) * wm1 + std::fabs(double(dv.z)) * hm1;
    double max_mag = 0.0;
    for (int row = 0; row < 3; ++row) {
        const double mag = std::fabs(double(m[0 + row])) * max_x + std::fabs(double(m[4 + row])) * max_y +
                           std::fabs(double(m[8 + row])) * max_z + std::fabs(double(m[12 + row]));
        if (mag > max_mag) max_mag = mag;
    }
    const double err_l = 1e-5 * max_mag + 1e-4;
    if (!std::isfinite(err_l)) return full();
    const double r_bound = 1.0 + err_l;
    const double r2_bound = r_bound * r_bound;
    if (!std::isfinite(r2_bound)) return full();

    double u0 = 0.0, u1 = wm1;
    double v0 = 0.0, v1 = hm1;
    double pad_u = 1e-4, pad_v = 1e-4;

    // Solve |c + a*u + b*v|^2 < r_bound^2 analytically for the tightest axis-aligned box in grid coords.
    if (w == 1 && h == 1) {
        if (!(dot3(c, c) < r2_bound)) return false;
    } else if (w == 1) {
        const double B = dot3(b, b);
        const double E = dot3(b, c);
        if (!(B > 1e-24) || !std::isfinite(B) || !std::isfinite(E)) return full();
        const double vc = -E / B;
        const D3 lc{c.x + b.x * vc, c.y + b.y * vc, c.z + b.z * vc};
        const double rem = r2_bound - dot3(lc, lc);
        if (!(rem > 0.0)) return false;
        const double hv = std::sqrt(rem / B);
        if (!std::isfinite(vc) || !std::isfinite(hv)) return full();
        pad_v = std::max(1e-4, 1e-12 * (std::fabs(vc) + hv));
        v0 = std::max(0.0, vc - hv - pad_v);
        v1 = std::min(hm1, vc + hv + pad_v);
        if (v0 > v1) return false;
    } else if (h == 1) {
        const double A = dot3(a, a);
        const double D = dot3(a, c);
        if (!(A > 1e-24) || !std::isfinite(A) || !std::isfinite(D)) return full();
        const double uc = -D / A;
        const D3 lc{c.x + a.x * uc, c.y + a.y * uc, c.z + a.z * uc};
        const double rem = r2_bound - dot3(lc, lc);
        if (!(rem > 0.0)) return false;
        const double hu = std::sqrt(rem / A);
        if (!std::isfinite(uc) || !std::isfinite(hu)) return full();
        pad_u = std::max(1e-4, 1e-12 * (std::fabs(uc) + hu));
        u0 = std::max(0.0, uc - hu - pad_u);
        u1 = std::min(wm1, uc + hu + pad_u);
        if (u0 > u1) return false;
    } else {
        const double A = dot3(a, a);
        const double B = dot3(b, b);
        const double C = dot3(a, b);
        const double D = dot3(a, c);
        const double E = dot3(b, c);
        const double det = A * B - C * C;
        if (!(A > 1e-24) || !(B > 1e-24) || !(det > 1e-6 * A * B) || !(det > 1e-24) ||
            !std::isfinite(det) || !std::isfinite(D) || !std::isfinite(E))
            return full();
        const double uc = (C * E - B * D) / det;
        const double vc = (C * D - A * E) / det;
        if (!std::isfinite(uc) || !std::isfinite(vc)) return full();
        const D3 lc{c.x + a.x * uc + b.x * vc, c.y + a.y * uc + b.y * vc, c.z + a.z * uc + b.z * vc};
        const double mag = std::fabs(c.x) + std::fabs(c.y) + std::fabs(c.z) +
                           (std::fabs(a.x) + std::fabs(a.y) + std::fabs(a.z)) * std::fabs(uc) +
                           (std::fabs(b.x) + std::fabs(b.y) + std::fabs(b.z)) * std::fabs(vc);
        const double dist_lc = std::max(0.0, std::sqrt(dot3(lc, lc)) - 1e-9 * mag);
        const double rem = r2_bound - dist_lc * dist_lc;
        if (!(rem > 0.0)) return false;
        const double hu = std::sqrt(rem * B / det);
        const double hv = std::sqrt(rem * A / det);
        if (!std::isfinite(hu) || !std::isfinite(hv)) return full();
        pad_u = std::max(1e-4, 1e-12 * (std::fabs(uc) + hu));
        pad_v = std::max(1e-4, 1e-12 * (std::fabs(vc) + hv));
        u0 = std::max(0.0, uc - hu - pad_u);
        u1 = std::min(wm1, uc + hu + pad_u);
        v0 = std::max(0.0, vc - hv - pad_v);
        v1 = std::min(hm1, vc + hv + pad_v);
        if (u0 > u1 || v0 > v1) return false;
    }

    if (spot) {
        // Active spot cells satisfy lz > 0 and 4*(lx^2 + ly^2) < lz^2, which implies
        // lz + 2*(nx*lx + ny*ly) > 0 for every unit 2D normal (nx, ny).
        auto clip_halfspace = [&](double k0, double ku, double kv) -> bool {
            if (!std::isfinite(k0) || !std::isfinite(ku) || !std::isfinite(kv)) return true;
            const double ku_best = k0 + kv * (kv > 0.0 ? v1 : v0);
            if (ku > 0.0) {
                u0 = std::max(u0, -ku_best / ku);
            } else if (ku < 0.0) {
                u1 = std::min(u1, -ku_best / ku);
            } else if (ku_best < 0.0) {
                return false;
            }
            if (u0 > u1) return false;
            const double kv_best = k0 + ku * (ku > 0.0 ? u1 : u0);
            if (kv > 0.0) {
                v0 = std::max(v0, -kv_best / kv);
            } else if (kv < 0.0) {
                v1 = std::min(v1, -kv_best / kv);
            } else if (kv_best < 0.0) {
                return false;
            }
            return v0 <= v1;
        };
        const double spot_slack = 4.0 * err_l;
        static constexpr double kInvSqrt2D = 0.70710678118654752440;
        static constexpr double kNormals[8][2] = {
            {1.0, 0.0},           {-1.0, 0.0},          {0.0, 1.0},           {0.0, -1.0},
            {kInvSqrt2D, kInvSqrt2D},  {-kInvSqrt2D, kInvSqrt2D},
            {kInvSqrt2D, -kInvSqrt2D}, {-kInvSqrt2D, -kInvSqrt2D},
        };
        for (int pass = 0; pass < 2; ++pass) {
            if (!clip_halfspace(c.z + err_l, a.z, b.z)) return false;
            for (const auto& n : kNormals) {
                const double k0 = c.z + 2.0 * (n[0] * c.x + n[1] * c.y) + spot_slack;
                const double ku = a.z + 2.0 * (n[0] * a.x + n[1] * a.y);
                const double kv = b.z + 2.0 * (n[0] * b.x + n[1] * b.y);
                if (!clip_halfspace(k0, ku, kv)) return false;
            }
        }
    }

    const int col0 = std::max(0, int(std::ceil(u0 - 1e-4)));
    const int col1 = std::min(w - 1, int(std::floor(u1 + 1e-4)));
    const int row0 = std::max(0, int(std::ceil(v0 - 1e-4)));
    const int row1 = std::min(h - 1, int(std::floor(v1 + 1e-4)));
    if (col0 > col1 || row0 > row1) return false;
    out = {col0, col1, row0, row1};
    return true;
}

#if defined(__vita__) && defined(__ARM_NEON)
namespace grid_neon {

// Copy only the active lights and their clamped grid bounds. Keeping each light's clamped
// [j0..j1] x [k0..k1_end) lets the inner 4-wide NEON loop run completely branchless with
// zero NEON-to-ARM (vget_lane_u32) pipeline stalls.
struct Light {
    int spot;
    int j0, j1;      // inclusive row bounds [j0..j1]
    int k0, k1_end;  // 4-aligned column chunk bounds [k0, k1_end)
    float dz;
    float pos[3], m[16], color[3];
};

struct Inputs {
    int w, h;
    int n;
    float z;
    alignas(16) float xs[64];
    float ys[36];
    Light lights[32];
};

using F = float32x4_t;
static inline F splat(float v) { return vdupq_n_f32(v); }

// Two Newton steps refine the hardware estimates before rounding to 8-bit light samples.
static inline F reciprocal(F v) {
    F r = vrecpeq_f32(v);
    r = vmulq_f32(r, vrecpsq_f32(v, r));
    return vmulq_f32(r, vrecpsq_f32(v, r));
}

static inline F inverse_sqrt(F v) {
    F r = vrsqrteq_f32(v);
    r = vmulq_f32(r, vrsqrtsq_f32(vmulq_f32(v, r), r));
    return vmulq_f32(r, vrsqrtsq_f32(vmulq_f32(v, r), r));
}

// Keep the vector scratch and optimization level local to this kernel. The caller bounds
// w to 64, including any padding needed for the final group of four horizontal samples.
__attribute__((noinline, noclone, optimize("O3"))) static void run(const Inputs& a, uint8_t* out) {
    const int w = a.w, h = a.h;
    const float z = a.z;
    const uint32x4_t black = vdupq_n_u32(0xff000000u);
    const F v_zero = splat(0.f), v_one = splat(1.f), v_half = splat(.5f), v_255 = splat(255.f);
    const F v_eps8 = splat(1e-8f), v_eps12 = splat(1e-12f), v_three = splat(3.f);
    for (int j = 0; j < h; ++j) {
        const float py = a.ys[j];
        alignas(16) F row[16][3];
        bool touched = false;

        auto accum = [&](const Light& l, auto is_spot) {
            constexpr bool Spot = decltype(is_spot)::value;
            const float dz = l.dz;
            const float dy = py - l.pos[1];
            const float* m = l.m;
            const F v_bx = splat(m[4] * py + m[8] * z + m[12]);
            const F v_by = splat(m[5] * py + m[9] * z + m[13]);
            const F v_bz = splat(m[6] * py + m[10] * z + m[14]);
            const F v_lx0 = splat(l.pos[0]);
            const F v_dy2_dz2 = splat(dy * dy + dz * dz);
            const float m0 = m[0], m1 = m[1], m2 = m[2];
            const float cr = l.color[0], cg = l.color[1], cb = l.color[2];
            for (int k = l.k0; k < l.k1_end; k += 4) {
                const F px = vld1q_f32(a.xs + k);
                const F lx = vmlaq_n_f32(v_bx, px, m0);
                const F ly = vmlaq_n_f32(v_by, px, m1);
                const F lz = vmlaq_n_f32(v_bz, px, m2);
                const F xy = vmlaq_f32(vmulq_f32(lx, lx), ly, ly);
                const F zz = vmulq_f32(lz, lz);
                const F d2 = vaddq_f32(xy, zz);
                uint32x4_t valid = vcltq_f32(d2, v_one);
                F xy4;
                if constexpr (Spot) {
                    xy4 = vmulq_n_f32(xy, 4.f);
                    valid = vandq_u32(valid, vcgtq_f32(lz, v_zero));
                    valid = vandq_u32(valid, vcltq_f32(xy4, zz));
                }

                const F fade = vminq_f32(v_one, vmulq_n_f32(vsubq_f32(v_one, d2), 2.7777778f));
                F f = vmulq_f32(fade, reciprocal(vmlaq_n_f32(v_one, d2, 25.f)));
                if constexpr (Spot) {
                    const F radius = vmulq_f32(xy4, reciprocal(vmaxq_f32(v_eps8, zz)));
                    const F u = vminq_f32(v_one, vmulq_n_f32(vsubq_f32(v_one, radius), 1.33333333f));
                    f = vmulq_f32(f, vmulq_f32(vmulq_f32(u, u), vmlsq_n_f32(v_three, u, 2.f)));
                }
                const F dx = vsubq_f32(px, v_lx0);
                const F length2 = vmlaq_f32(v_dy2_dz2, dx, dx);
                f = vmulq_f32(f, vmulq_n_f32(inverse_sqrt(vmaxq_f32(v_eps12, length2)), dz));
                F* dst = row[k >> 2];
                dst[0] = vbslq_f32(valid, vmlaq_n_f32(dst[0], f, cr), dst[0]);
                dst[1] = vbslq_f32(valid, vmlaq_n_f32(dst[1], f, cg), dst[1]);
                dst[2] = vbslq_f32(valid, vmlaq_n_f32(dst[2], f, cb), dst[2]);
            }
        };

        for (int i = 0; i < a.n; ++i) {
            const auto& l = a.lights[i];
            if (j < l.j0 || j > l.j1) continue;
            if (!touched) {
                touched = true;
                for (int k = 0; k < w; k += 4) {
                    row[k >> 2][0] = v_zero;
                    row[k >> 2][1] = v_zero;
                    row[k >> 2][2] = v_zero;
                }
            }
            if (l.spot) accum(l, std::true_type{});
            else accum(l, std::false_type{});
        }

        if (!touched) {
            for (int k = 0; k < w; k += 4) {
                if (k + 4 <= w) {
                    vst1q_u8(out + 4 * k, vreinterpretq_u8_u32(black));
                } else {
                    static constexpr uint32_t kBlackTail[4] = {0xff000000u, 0xff000000u, 0xff000000u, 0xff000000u};
                    std::memcpy(out + 4 * k, kBlackTail, size_t(w - k) * 4);
                }
            }
            out += 4 * w;
            continue;
        }

        // Each lane is one little-endian RGBA texel. Rows are tightly packed.
        for (int k = 0; k < w; k += 4) {
            const F r = vminq_f32(v_255, vmaxq_f32(v_zero, vmlaq_n_f32(v_half, row[k >> 2][0], 63.75f)));
            const F g = vminq_f32(v_255, vmaxq_f32(v_zero, vmlaq_n_f32(v_half, row[k >> 2][1], 63.75f)));
            const F b = vminq_f32(v_255, vmaxq_f32(v_zero, vmlaq_n_f32(v_half, row[k >> 2][2], 63.75f)));
            uint32x4_t pack = vorrq_u32(black, vcvtq_u32_f32(r));
            pack = vorrq_u32(pack, vshlq_n_u32(vcvtq_u32_f32(g), 8));
            pack = vorrq_u32(pack, vshlq_n_u32(vcvtq_u32_f32(b), 16));
            if (k + 4 <= w) {
                vst1q_u8(out + 4 * k, vreinterpretq_u8_u32(pack));
            } else {
                uint32_t tail[4];
                vst1q_u32(tail, pack);
                std::memcpy(out + 4 * k, tail, size_t(w - k) * 4);
            }
        }
        out += 4 * w;
    }
}

}  // namespace grid_neon
#endif

// The caller establishes an orthographic, constant-Z sprite. Sample the built-in point
// and spot attenuation at grid nodes in world space, encoding [0, 4] in each RGB byte.
bool SpriteLightGrid::compute(const SpriteSpotPlane& plane, const Matrix4& vp, const gfx::Viewport& view,
                              const ObjectLights& ol, int spacing) {
    if ((spacing != 16 && spacing != 24) || view.width <= 0 || view.height <= 0 ||
        !vp.m[0] || !vp.m[5] || !ol.add || !ol.add_kind || ol.add_count < 1 || ol.add_count > 32 ||
        (ol.add_count == 1 && ol.add_kind[0] != AddKind::Spot))
        return false;
    for (unsigned i = 0; i < ol.add_count; ++i)
        if (!ol.add[i] || (ol.add_kind[i] != AddKind::Point && ol.add_kind[i] != AddKind::Spot)) return false;
    step = spacing;
    const auto& v = plane.visible;
    if (v.x < 0 || v.y < 0 || v.width <= 0 || v.height <= 0 || v.width > 960 - v.x || v.height > 544 - v.y)
        return false;
    x = v.x / step * step;
    y = v.y / step * step;
    w = (v.width + v.x - x + step - 1) / step + 1;
    h = (v.height + v.y - y + step - 1) / step + 1;
    if (w > 64 || h > 36) return false;
    bytes.resize(w * h * 4);
    const float z = plane.lo.z;
    const int w_pad = (w + 3) & ~3;
    alignas(16) float xs[64];
    for (int i = 0; i < w_pad; ++i) xs[i] = ((x + i * step - view.x) * 2.f / view.width - 1 - vp.m[12]) / vp.m[0];
    float ys[36];
    for (int j = 0; j < h; ++j) ys[j] = (1 - (y + j * step - view.y) * 2.f / view.height - vp.m[13]) / vp.m[5];
    const Vector3 origin{xs[0], ys[0], z};
    const Vector3 du{float((double(step) * 2.0 / view.width) / vp.m[0]), 0.f, 0.f};
    const Vector3 dv{0.f, float((-double(step) * 2.0 / view.height) / vp.m[5]), 0.f};
#if defined(__vita__) && defined(__ARM_NEON)
    static const bool neon = env_switch("RADICAL_GRID_NEON", false);
    if (neon) {
        // Shared scratch follows the renderer's single-threaded grid lifetime.
        static grid_neon::Inputs a;
        a.w = w; a.h = h; a.z = z;
        std::memcpy(a.xs, xs, size_t(w_pad) * sizeof(float));
        std::memcpy(a.ys, ys, size_t(h) * sizeof(float));
        a.n = 0;
        for (unsigned i = 0; i < ol.add_count; ++i) {
            const auto& src = *ol.add[i];
            const float dz = z - src.light_pos[2];
            if (!(dz > 0)) continue;
            const bool spot = ol.add_kind[i] == AddKind::Spot;
            LightGridBounds b;
            if (!light_grid_cell_bounds(origin, du, dv, w, h, src.world_to_light, spot, b)) continue;
            auto& dst = a.lights[a.n++];
            dst.spot = spot;
            dst.j0 = b.row0;
            dst.j1 = b.row1;
            dst.k0 = b.col0 & ~3;
            dst.k1_end = (b.col1 + 4) & ~3;
            dst.dz = dz;
            std::memcpy(dst.pos, src.light_pos, sizeof dst.pos);
            std::memcpy(dst.m, src.world_to_light, sizeof dst.m);
            std::memcpy(dst.color, src.light_color, sizeof dst.color);
        }
        grid_neon::run(a, bytes.data());
        RLOG_ONCE("render", "NEON sprite light grid");
        static uint64_t next_grid_ver = 1;
        content_version = next_grid_ver++;
        return true;
    }
#endif
    struct ClampedLight {
        const LightBlock* block;
        LightGridBounds bounds;
        float dz;
        bool spot;
    };
    ClampedLight active[32];
    unsigned active_count = 0;
    for (unsigned i = 0; i < ol.add_count; ++i) {
        const auto& l = *ol.add[i];
        const float dz = z - l.light_pos[2];
        if (!(dz > 0)) continue;
        const bool spot = ol.add_kind[i] == AddKind::Spot;
        LightGridBounds b;
        if (!light_grid_cell_bounds(origin, du, dv, w, h, l.world_to_light, spot, b)) continue;
        active[active_count++] = {&l, b, dz, spot};
    }
    for (int j = 0; j < h; ++j) {
        const float py = ys[j];
        float row[64][3];
        bool touched = false;
        for (unsigned i = 0; i < active_count; ++i) {
            const auto& cl = active[i];
            if (j < cl.bounds.row0 || j > cl.bounds.row1) continue;
            if (!touched) {
                touched = true;
                std::memset(row, 0, size_t(w) * sizeof(row[0]));
            }
            const auto& l = *cl.block;
            const float dz = cl.dz;
            const float dy = py - l.light_pos[1];
            const float* m = l.world_to_light;
            const float bx = m[4] * py + m[8] * z + m[12];
            const float by = m[5] * py + m[9] * z + m[13];
            const float bz = m[6] * py + m[10] * z + m[14];
            const bool spot = cl.spot;
            for (int k = cl.bounds.col0; k <= cl.bounds.col1; ++k) {
                const float px = xs[k];
                const float lz = m[2] * px + bz;
                if (spot && lz <= 0) continue;
                const float lx = m[0] * px + bx, ly = m[1] * px + by;
                const float xy = lx * lx + ly * ly, zz = lz * lz, d2 = xy + zz;
                if (!(d2 < 1) || (spot && xy * 4 >= zz)) continue;
                float f = std::min(1.f, (1.f - d2) * 2.7777778f) / (1.f + 25 * d2);
                if (spot) {
                    const float u = std::min(1.f, (1 - 4 * xy / std::max(1e-8f, zz)) * 1.33333333f);
                    f *= u * u * (3 - 2 * u);
                }
                const float dx = px - l.light_pos[0];
                f *= dz / std::sqrt(std::max(1e-12f, dx * dx + dy * dy + dz * dz));
                for (int q = 0; q < 3; ++q) row[k][q] += l.light_color[q] * f;
            }
        }
        uint8_t* dst = bytes.data() + 4 * j * w;
        if (!touched) {
            for (int k = 0; k < w; ++k) {
                dst[4 * k + 0] = 0;
                dst[4 * k + 1] = 0;
                dst[4 * k + 2] = 0;
                dst[4 * k + 3] = 255;
            }
            continue;
        }
        for (int k = 0; k < w; ++k) {
            dst[4 * k + 3] = 255;
            for (int q = 0; q < 3; ++q)
                dst[4 * k + q] = uint8_t(std::min(255.f, std::max(0.f, row[k][q] * 63.75f + .5f)));
        }
    }
    static uint64_t next_grid_ver = 1;
    content_version = next_grid_ver++;
    return true;
}

SpriteSpotScissor sprite_spot_scissor(const SpriteSpotPlane& plane, const LightBlock& light,
                                       const gfx::Viewport* volume, bool opaque) {
    // All rectangles are half-open device pixels. Keep the original plane mapping for the cone math.
    auto intersect = [](const gfx::Viewport& a, const gfx::Viewport& b) {
        const int x = std::max(a.x, b.x), y = std::max(a.y, b.y);
        const int right = std::min(a.x + a.width, b.x + b.width);
        const int bottom = std::min(a.y + a.height, b.y + b.height);
        return gfx::Viewport{x, y, std::max(0, right - x), std::max(0, bottom - y)};
    };
    const auto& v = plane.visible;
    const auto footprint = volume ? intersect(v, *volume) : v;
    const int visible = footprint.width * footprint.height;
    if (visible < kMinSpriteSpotPixels) return {};

    // In the built-in SPOT shader, cookie > 0 implies 2*length(lightCoord.xy) < max(z, 1e-4)
    // and z > 0. Bound that disc by eight tangent planes. The range fade can only shrink it.
    // Evaluate the same affine light coordinates at the visible rectangle's origin and along its axes.
    Matrix4 m;
    std::memcpy(m.m, light.world_to_light, sizeof m.m);
    // A spot matrix has w == z. Avoid ill-conditioned coordinates and non-finite inputs before
    // returning Empty on any one half-space.
    for (int col = 0; col < 4; col++)
        if (m.at(3, col) != m.at(2, col)) return {};
    for (int i = 0; i < 3; i++) {
        const float mag = std::fabs(m.at(i, 0)) * plane.magnitude[0] + std::fabs(m.at(i, 1)) * plane.magnitude[1] +
                          std::fabs(m.at(i, 2) * plane.lo.z) + std::fabs(m.at(i, 3));
        if (!(mag < 64)) return {};
    }
    const Vector3 a = m.point(plane.lo);
    const Vector3 dx = m.vector({plane.hi.x - plane.lo.x, 0, 0});
    const Vector3 dy = m.vector({0, plane.hi.y - plane.lo.y, 0});
    float l = 0, r = 1, t = 0, b = 1;
    static constexpr Vector2 normals[] = {
        {1, 0}, {-1, 0}, {0, 1}, {0, -1},
        {kInvSqrt2, kInvSqrt2}, {-kInvSqrt2, kInvSqrt2}, {kInvSqrt2, -kInvSqrt2}, {-kInvSqrt2, -kInvSqrt2},
    };
    for (Vector2 n : normals) {
        auto distance = [n](Vector3 p) { return p.z + 2 * (n.x * p.x + n.y * p.y); };
        // Leave slack for the shader's reciprocal clamp, interpolation and half precision.
        const float c = distance(a) + 0.002f, x = distance(dx), y = distance(dy);
        if (!std::isfinite(c) || !std::isfinite(x) || !std::isfinite(y)) return {};
        // For c + x*u + y*v >= 0, keep every u that can pass at the best v and vice versa.
        const float cx = c + y * (y > 0 ? b : t), cy = c + x * (x > 0 ? r : l);
        if (x > 0) l = std::max(l, -cx / x);
        if (x < 0) r = std::min(r, -cx / x);
        if (y > 0) t = std::max(t, -cy / y);
        if (y < 0) b = std::min(b, -cy / y);
        if (l > r || t > b) return {LightScissorKind::Empty, {}};
    }
    const int x0 = std::max(0, int(std::floor(l * v.width)) - kScissorPadPx);
    const int y0 = std::max(0, int(std::floor(t * v.height)) - kScissorPadPx);
    const int x1 = std::min(v.width, int(std::ceil(r * v.width)) + kScissorPadPx);
    const int y1 = std::min(v.height, int(std::ceil(b * v.height)) + kScissorPadPx);
    gfx::Viewport rgb{v.x + x0, v.y + y0, x1 - x0, y1 - y0};
    if (volume) rgb = intersect(rgb, *volume);
    const int area = rgb.width * rgb.height;
    if (!area) return {LightScissorKind::Empty, {}};
    // If the destination alpha is already one, a single clipped RGBA draw suffices.
    if (opaque) {
        // Estimate the reduction in viewport pixels before GXM rounds the region out to tiles.
        if (visible - area < 8192) return {};
        return {LightScissorKind::Clipped, rgb, false};
    }
    // Keep a margin for the extra sample, blend and submission even with the two-instruction replay.
    // The 16384 side limit keeps both products in range. Reject exactly 60%, require the replay at 50%.
    if (5 * area >= 3 * visible) return {};
    return {LightScissorKind::Clipped, rgb, 2 * area >= visible};
}

// --- per camera: the scene's lights --------------------------------------------------------------------------------

namespace {

struct FrameLight {
    const Light* light = nullptr;
    uint64_t light_creation = 0;
    int32_t type = Light::Point;
    int32_t render_mode = Light::Auto;
    int32_t mask_channel = -1;
    uint32_t mask = 0;
    Vector3 pos{0, 0, 0};
    Quaternion rot{0, 0, 0, 1};
    Vector3 to_light{0, 0, -1};  // directional: unit vector towards the light (minus its forward)
    Vector3 right{1, 0, 0};
    Vector3 up{0, 1, 0};
    Vector3 fwd{0, 0, 1};
    float range = 10.0f;
    float range_sq = 100.0f;
    float vertex_atten = 0.25f;
    Vector3 aabb_min{0, 0, 0};
    Vector3 aabb_max{0, 0, 0};
    Color raw_color{1, 1, 1, 1};
    float raw_intensity = 1.0f;
    float color[3] = {};        // the shader's: color x intensity, in the active colour space
    float color_linear[3] = {};  // for the spherical harmonics, which are linear
    float luminance = 0.0f;
    Matrix4 world_to_local = Matrix4::identity();
    float spot_angle = 30.0f;
    float cookie_size_x = 10.0f;
    float cookie_size_y = 10.0f;
    float prepass_cotangent = 0;  // default spot cone, shared by every receiver this frame
    SpotCone cone;
    Texture* cookie = nullptr;
    uint64_t cookie_creation = 0;
    int32_t cookie_dim = 0;
    bool add_ready = false;
    LightBlock add;
    // Cached screen-space scissor for ForwardAdd (recomputed only when camera/viewport changes).
    uint64_t scissor_gl_ver = 0;
    gfx::Viewport scissor_vp{};
    int scissor_tw = 0, scissor_th = 0;
    LightScissorResult scissor_cached;
};

struct DirtyLocalRegion {
    uint32_t layer_mask = 0;  // union of old | new culling_mask of the modified local light
    Vector3 old_min{0, 0, 0};
    Vector3 old_max{0, 0, 0};
    Vector3 new_min{0, 0, 0};
    Vector3 new_max{0, 0, 0};
};

struct RenderSettingsSnap {
    int32_t ambient_mode = -1;
    Color ambient_sky{}, ambient_equator{}, ambient_ground{};
    float ambient_intensity = 0.0f;
    float ambient_probe[27] = {};
    int32_t spot_cookie_id = 0;
    int32_t default_spot_cookie_id = 0;
    Texture* spot_cookie = nullptr;
    uint64_t spot_cookie_creation = 0;
};

struct FrameLights {
    static constexpr size_t kDirtyLocalCap = 256;

    uint64_t serial = 0;  // the camera render it was gathered for (begin_camera_lighting)
    int frame = -1;
    const Camera* camera = nullptr;
    uint64_t generation = 0;
    int32_t active_scene = -1;
    bool linear = false;
    gfx::Device* tex_dev = nullptr;
    bool sh_zero = true;      // the ambient SH (unity_SH*) is zero
    // Global/structural epoch: bumped on ambient/RenderSettings/color-space/device/directional/light-set changes.
    // Unchanged when only existing bounded local (Point/Spot) lights move or change properties in-place.
    uint64_t epoch = 0;
    // Local-light mutation counter within the current global `epoch`, paired with a bounded ring of dirty AABBs.
    uint64_t local_epoch = 0;
    uint64_t dirty_log_head = 0;
    DirtyLocalRegion dirty_log[kDirtyLocalCap];
    // Monotonic content epoch bumped whenever either `epoch` or `local_epoch` advances.
    uint64_t content_epoch = 0;
    uint32_t local_layer_mask = 0;      // union of culling masks of all non-directional lights
    uint32_t dir_layer_mask = 0;        // union of culling masks of all directional lights
    uint32_t multi_dir_layer_mask = 0;  // layers hit by 2+ directional lights
    uint32_t dir_cookie_layer_mask = 0;  // layers hit by a directional light with a 2D cookie
    std::vector<FrameLight> lights;
    float ambient_sh[7][4] = {};
    SHPoly ambient;
    float ambient_sky[4] = {}, ambient_equator[4] = {}, ambient_ground[4] = {}, lightmodel[4] = {};
    Texture* spot_cookie = nullptr;
    bool spot_cookie_custom = false;
    RenderSettingsSnap rs_snap;
    LightBlock base_template;  // pre-filled with ambient_* and default identity world_to_light
    const LightBlock* plain_base = nullptr;  // cached base block when main == plain_base_main, pass0_n == 0, no SH lights
    uint64_t plain_base_ver = 0;
    int32_t plain_base_main = -2;
};
FrameLights g_frame;
uint64_t g_epoch = 1;
uint64_t g_content_epoch = 1;
uint64_t g_camera_serial = 1;  // bumped as each camera render starts

struct FrameAmbientCache {
    uint64_t serial = 0;
    int frame = -1;
    uint64_t generation = 0;
    int32_t active_scene = -1;
    bool linear = false;
    Color sky{}, equator{}, ground{};
    FrameAmbient value{};
};
FrameAmbientCache g_ambient;
uint64_t g_ambient_version = 1;

void compute_ambient_colors(const RenderSettings& rs, bool lin, float sky[4], float equator[4], float ground[4],
                            float lightmodel[4]) {
    auto store = [&](const Color& c, float out[4]) {
        if (lin) {
            out[0] = srgb_to_linear(std::max(0.0f, c.r));
            out[1] = srgb_to_linear(std::max(0.0f, c.g));
            out[2] = srgb_to_linear(std::max(0.0f, c.b));
        } else {
            out[0] = c.r;
            out[1] = c.g;
            out[2] = c.b;
        }
        out[3] = c.a;
    };
    store(rs.ambient_sky, sky);
    store(rs.ambient_equator, equator);
    store(rs.ambient_ground, ground);
    // Unity defines UNITY_LIGHTMODEL_AMBIENT as (glstate_lightmodel_ambient * 2), so the engine uploads
    // half the ambient sky color and compiled shaders double it back.
    for (int i = 0; i < 4; i++) lightmodel[i] = sky[i] * 0.5f;
}

struct DeviceTextures {
    gfx::Device* dev = nullptr;
    std::unique_ptr<gfx::Texture> attenuation;
    std::unique_ptr<gfx::Texture> spot;
};
DeviceTextures& g_tex = *new DeviceTextures();  // never destroyed: the device may go first at exit

void ensure_textures() {
    gfx::Device* dev = device();
    if (g_tex.dev == dev && g_tex.attenuation) return;
    g_tex = DeviceTextures{};
    g_tex.dev = dev;
    if (!dev) return;
    // The point and spot lights' falloff by squared distance over range squared (Unity's attenuation lookup).
    constexpr int kW = 1024;
    std::vector<uint8_t> px(size_t(kW) * 4);
    for (int i = 0; i < kW; i++) {
        const float d2 = (float(i) + 0.5f) / float(kW);
        const uint8_t v = uint8_t(std::lround(std::clamp(light_attenuation(d2), 0.0f, 1.0f) * 255.0f));
        px[size_t(i) * 4 + 0] = px[size_t(i) * 4 + 1] = px[size_t(i) * 4 + 2] = px[size_t(i) * 4 + 3] = v;
    }
    gfx::TextureDesc d;
    d.width = kW;
    d.height = 1;
    g_tex.attenuation = dev->create_texture(d, px.data());
    // A soft spot cookie for scenes without RenderSettings' (Unity's default "Soft": a disc fading to its edge).
    constexpr int kS = 64;
    std::vector<uint8_t> sp(size_t(kS) * kS * 4);
    for (int y = 0; y < kS; y++)
        for (int x = 0; x < kS; x++) {
            const float fx = (float(x) + 0.5f) / kS * 2.0f - 1.0f, fy = (float(y) + 0.5f) / kS * 2.0f - 1.0f;
            const float r = std::sqrt(fx * fx + fy * fy);
            const float a = std::clamp((1.0f - r) / 0.5f, 0.0f, 1.0f);
            const uint8_t v = uint8_t(std::lround(a * a * (3.0f - 2.0f * a) * 255.0f));
            uint8_t* p = &sp[(size_t(y) * kS + size_t(x)) * 4];
            p[0] = p[1] = p[2] = p[3] = v;
        }
    d.width = d.height = kS;
    g_tex.spot = dev->create_texture(d, sp.data());
}

gfx::Sampler clamp_bilinear() {
    gfx::Sampler s;
    s.filter = gfx::Filter::Bilinear;
    s.wrap_u = s.wrap_v = gfx::Wrap::Clamp;
    return s;
}

gfx::Sampler spot_cookie_sampler(const Texture* cookie) {
    gfx::Sampler s = clamp_bilinear();
    if (cookie) {
        const gfx::Sampler cs = cookie->sampler();
        s.filter = cs.filter;
        s.aniso = cs.aniso;
    }
    return s;
}

float luminance(const float c[3]) { return 0.299f * c[0] + 0.587f * c[1] + 0.114f * c[2]; }

inline bool float_eq_bits(float a, float b) { return std::memcmp(&a, &b, sizeof(float)) == 0; }

// Conservative AABB overlap check (returns true on NaN so invalid bounds force cache recompute).
inline bool aabb_may_overlap(const Vector3& amin, const Vector3& amax, const Vector3& bmin, const Vector3& bmax) {
    return !(amax.x < bmin.x || amin.x > bmax.x || amax.y < bmin.y || amin.y > bmax.y || amax.z < bmin.z ||
             amin.z > bmax.z);
}

void populate_frame_light(FrameLight& fl, const Light* l, const Vector3& pos, const Quaternion& rot, Texture* ck,
                          bool lin) {
    fl = FrameLight{};
    fl.light = l;
    fl.light_creation = l->creation;
    fl.type = l->type;
    fl.render_mode = l->render_mode;
    fl.mask_channel = l->baking.mask_channel;
    fl.mask = l->culling_mask;
    fl.range = l->range;
    fl.range_sq = fl.range * fl.range;
    fl.vertex_atten = fl.type == Light::Directional ? 0.0f : 25.0f / fl.range_sq;
    fl.spot_angle = l->spot_angle;
    fl.cookie_size_x = l->cookie_size;
    fl.cookie_size_y = l->effective_cookie_size_y();
    fl.raw_color = l->color;
    fl.raw_intensity = l->intensity;
    const float rgb[3] = {l->color.r, l->color.g, l->color.b};
    for (int i = 0; i < 3; i++) {
        const float lc = srgb_to_linear(std::max(0.0f, rgb[i]));
        fl.color[i] = (lin ? lc : rgb[i]) * l->intensity;
        fl.color_linear[i] = lc * l->intensity;
    }
    fl.luminance = luminance(fl.color);
    fl.pos = pos;
    fl.rot = rot;
    fl.right = rotate(rot, Vector3{1, 0, 0});
    fl.up = rotate(rot, Vector3{0, 1, 0});
    fl.fwd = rotate(rot, Vector3{0, 0, 1});
    fl.to_light = {-fl.fwd.x, -fl.fwd.y, -fl.fwd.z};
    fl.world_to_local = Matrix4::trs(fl.pos, rot, Vector3{1, 1, 1}).inverse();
    fl.cookie = ck;
    fl.cookie_creation = ck ? ck->creation : 0;
    fl.cookie_dim = ck ? ck->texture_dimension() : 0;
    if (fl.type != Light::Directional) {
        if (fl.type == Light::Spot && std::isfinite(fl.spot_angle) && fl.spot_angle > 0.0f && fl.spot_angle < 179.0f) {
            Vector3 hull[9];
            build_spot_hull(fl.pos, fl.right, fl.up, fl.fwd, fl.range, spot_slope(fl.spot_angle), hull);
            Vector3 mn = hull[0], mx = hull[0];
            for (int k = 1; k < 9; ++k) {
                if (hull[k].x < mn.x) mn.x = hull[k].x;
                if (hull[k].y < mn.y) mn.y = hull[k].y;
                if (hull[k].z < mn.z) mn.z = hull[k].z;
                if (hull[k].x > mx.x) mx.x = hull[k].x;
                if (hull[k].y > mx.y) mx.y = hull[k].y;
                if (hull[k].z > mx.z) mx.z = hull[k].z;
            }
            const float pad = fl.range * 1e-3f;
            fl.aabb_min = {mn.x - pad, mn.y - pad, mn.z - pad};
            fl.aabb_max = {mx.x + pad, mx.y + pad, mx.z + pad};
        } else {
            fl.aabb_min = {fl.pos.x - fl.range, fl.pos.y - fl.range, fl.pos.z - fl.range};
            fl.aabb_max = {fl.pos.x + fl.range, fl.pos.y + fl.range, fl.pos.z + fl.range};
        }
    }
    if (fl.type == Light::Spot && !fl.cookie && std::isfinite(fl.spot_angle))
        fl.prepass_cotangent = 1.0f / spot_slope(fl.spot_angle);
}

inline bool has_directional_cookie(const FrameLight& fl) {
    return fl.type == Light::Directional && fl.cookie && fl.cookie->texture_dimension() == 2;
}

bool cookie_add_valid(const FrameLight& fl, const Texture* eff_cookie, gfx::Device* cur_dev) {
    if (!fl.add_ready) return true;
    if (fl.type == Light::Spot) {
        if (!eff_cookie) {
            gfx::Texture* def = g_tex.spot.get();
            const uint64_t def_id = def ? def->alloc_id : 0;
            return fl.add.pending_cookie == 0 && fl.add.cookie_id == 0 && fl.add.tex0 == def &&
                   fl.add.tex0_alloc_id == def_id && fl.add.sampler0 == clamp_bilinear();
        }
        if (fl.add.cookie_id != eff_cookie->instance_id) return false;
        if (fl.add.pending_cookie != 0) {
            gfx::Texture* def = g_tex.spot.get();
            const uint64_t def_id = def ? def->alloc_id : 0;
            return fl.add.pending_cookie == eff_cookie->instance_id && fl.add.tex0 == def &&
                   fl.add.tex0_alloc_id == def_id;
        }
        if (!(fl.add.sampler0 == spot_cookie_sampler(eff_cookie))) return false;
        gfx::Texture* g = eff_cookie->resident_gpu();
        if (!g) {
            // No resident clean GPU backing (evicted, reinitialized, released, dirty, or not yet uploaded).
            // Only reuse when there is no active device and we previously fell back to null.
            return cur_dev == nullptr && fl.add.tex0 == nullptr && fl.add.tex0_alloc_id == 0;
        }
        return fl.add.tex0 == g && fl.add.tex0_alloc_id == g->alloc_id;
    }
    if (fl.type == Light::Directional) {
        if (!eff_cookie) {
            return !fl.add.directional_cookie && fl.add.cookie_id == 0 && fl.add.tex0 == nullptr &&
                   fl.add.tex0_alloc_id == 0;
        }
        if (!fl.add.directional_cookie || fl.add.cookie_id != eff_cookie->instance_id) return false;
        if (!(fl.add.sampler0 == eff_cookie->sampler())) return false;
        gfx::Texture* g = eff_cookie->resident_gpu();
        if (!g) {
            return cur_dev == nullptr && fl.add.tex0 == nullptr && fl.add.tex0_alloc_id == 0;
        }
        return fl.add.tex0 == g && fl.add.tex0_alloc_id == g->alloc_id;
    }
#ifndef __vita__
    if (fl.type == Light::Point) {
        if (!eff_cookie) return !fl.add.point_cookie && fl.add.cookie_id == 0;
        if (!fl.add.point_cookie || fl.add.cookie_id != eff_cookie->instance_id) return false;
        if (!(fl.add.sampler0 == eff_cookie->sampler())) return false;
        if (fl.add.tex0 != nullptr) {
            gfx::Texture* g = eff_cookie->resident_gpu();
            return g != nullptr && fl.add.tex0 == g && fl.add.tex0_alloc_id == g->alloc_id;
        }
        return true;
    }
#endif
    return true;
}

void gather(const Camera* cam) {
    if (g_active_lights_need_resync.exchange(false, std::memory_order_acq_rel)) {
        g_active_lights.resync_all(g_lights);
    }
    const std::vector<Light*>& active_lights = g_active_lights.sorted_snapshot();

    FrameLights& f = g_frame;
    const bool lin = linear_space();
    gfx::Device* cur_dev = device();
    const RenderSettings& rs = active_render_settings();
    Texture* cur_spot_cookie = nullptr;
    bool cur_spot_cookie_custom = false;
    if (rs.spot_cookie_id) {
        if (auto* tex = fast_object_cast<Texture>(find_object(rs.spot_cookie_id)); tex && !tex->is_destroyed()) {
            cur_spot_cookie = tex;
            cur_spot_cookie_custom = (rs.spot_cookie_id != rs.default_spot_cookie_id);
        }
    }

    const RenderSettingsSnap& s = f.rs_snap;
    const bool rs_changed =
        f.epoch == 0 || f.frame < 0 || f.linear != lin || f.tex_dev != cur_dev ||
        s.ambient_mode != rs.ambient_mode || !float_eq_bits(s.ambient_intensity, rs.ambient_intensity) ||
        std::memcmp(&s.ambient_sky, &rs.ambient_sky, sizeof(Color)) != 0 ||
        std::memcmp(&s.ambient_equator, &rs.ambient_equator, sizeof(Color)) != 0 ||
        std::memcmp(&s.ambient_ground, &rs.ambient_ground, sizeof(Color)) != 0 ||
        std::memcmp(s.ambient_probe, rs.ambient_probe, sizeof(s.ambient_probe)) != 0 ||
        s.spot_cookie_id != rs.spot_cookie_id || s.default_spot_cookie_id != rs.default_spot_cookie_id ||
        cur_spot_cookie != s.spot_cookie ||
        (cur_spot_cookie && cur_spot_cookie->creation != s.spot_cookie_creation);

    bool in_place = !rs_changed;
    bool any_local_changed = false;
    bool any_mask_changed = false;
    static std::vector<DirtyLocalRegion> pending_dirty;
    pending_dirty.clear();

    if (rs_changed) f.lights.clear();

    size_t idx = 0;
    for (const Light* l : active_lights) {
        if (!light_live(l)) continue;
        // Fully baked lights remain enabled components. Only mixed and realtime
        // lighting need a live contribution once baking has completed.
        if (l->baking.is_baked && l->baking.bake_type == LightBakingOutput::Baked) continue;
        if (l->type != Light::Directional && l->type != Light::Point && l->type != Light::Spot) continue;
        if (!(l->intensity > 0.0f) || (l->color.r <= 0.0f && l->color.g <= 0.0f && l->color.b <= 0.0f)) continue;
        if (l->type != Light::Directional && !(l->range > 0.0f)) continue;

        Transform* t = l->game_object->transform();
        const Vector3 pos = t ? t->position() : Vector3{0, 0, 0};
        const Quaternion rot = t ? t->rotation() : Quaternion{0, 0, 0, 1};
        Texture* ck = l->cookie();
        const int32_t ck_dim = ck ? ck->texture_dimension() : 0;
        const int32_t mask_channel = l->baking.mask_channel;

        if (in_place) {
            if (idx < f.lights.size()) {
                FrameLight& fl = f.lights[idx];
                if (fl.light == l && fl.light_creation == l->creation) {
                    const Texture* eff_cookie =
                        (l->type == Light::Spot)                                  ? (ck ? ck : cur_spot_cookie)
                        : (l->type == Light::Directional && ck && ck_dim == 2)   ? ck
#ifndef __vita__
                        : (l->type == Light::Point && ck && ck_dim == 4)         ? ck
#endif
                                                                                  : nullptr;
                    const bool same_cookie_gpu = cookie_add_valid(fl, eff_cookie, cur_dev);
                    const bool same_props =
                        fl.type == l->type && fl.render_mode == l->render_mode && fl.mask == l->culling_mask &&
                        fl.mask_channel == mask_channel && float_eq_bits(fl.range, l->range) &&
                        float_eq_bits(fl.spot_angle, l->spot_angle) &&
                        float_eq_bits(fl.cookie_size_x, l->cookie_size) &&
                        float_eq_bits(fl.cookie_size_y, l->effective_cookie_size_y()) &&
                        float_eq_bits(fl.raw_intensity, l->intensity) &&
                        std::memcmp(&fl.raw_color, &l->color, sizeof(Color)) == 0 && fl.cookie == ck &&
                        (!ck || fl.cookie_creation == ck->creation) && fl.cookie_dim == ck_dim && same_cookie_gpu;
                    const bool same_pose =
                        std::memcmp(&fl.pos, &pos, sizeof(Vector3)) == 0 &&
                        std::memcmp(&fl.rot, &rot, sizeof(Quaternion)) == 0;
                    if (same_props && same_pose) {
                        ++idx;
                        continue;
                    }
                    if (fl.type != Light::Directional && l->type != Light::Directional) {
                        // Bounded local light changed in-place: update only this entry and log its old + new
                        // world AABBs so unaffected objects keep their cached ObjectLights and block versions.
                        const uint32_t old_mask = fl.mask;
                        const Vector3 old_min = fl.aabb_min;
                        const Vector3 old_max = fl.aabb_max;
                        populate_frame_light(fl, l, pos, rot, ck, lin);
                        pending_dirty.push_back({old_mask | fl.mask, old_min, old_max, fl.aabb_min, fl.aabb_max});
                        any_local_changed = true;
                        if (fl.mask != old_mask) any_mask_changed = true;
                        ++idx;
                        continue;
                    }
                    // Directional light changed (or type switched to/from Directional): requires global epoch bump.
                    in_place = false;
                    populate_frame_light(fl, l, pos, rot, ck, lin);
                    f.lights.resize(idx + 1);
                    ++idx;
                    continue;
                }
                // Light identity/order changed at idx: truncate stale tail and rebuild from idx onward.
                in_place = false;
                f.lights.resize(idx);
            } else {
                // Active contributing light count grew: structural change requires global epoch bump.
                in_place = false;
            }
        }

        FrameLight fl;
        populate_frame_light(fl, l, pos, rot, ck, lin);
        f.lights.push_back(fl);
        ++idx;
    }

    if (in_place && idx != f.lights.size()) {
        // One or more trailing contributing lights were removed: structural change requires global epoch bump.
        in_place = false;
        f.lights.resize(idx);
    }

    f.serial = g_camera_serial;
    f.frame = frame_number();
    f.camera = cam;
    f.generation = g_lights_generation;
    f.active_scene = player::active_scene_handle();

    if (in_place) {
        if (any_local_changed) {
            f.local_epoch++;
            f.content_epoch = ++g_content_epoch;
            for (const DirtyLocalRegion& dr : pending_dirty) {
                f.dirty_log[f.dirty_log_head & (FrameLights::kDirtyLocalCap - 1)] = dr;
                f.dirty_log_head++;
            }
            if (any_mask_changed) {
                f.local_layer_mask = 0;
                for (const FrameLight& fl : f.lights) {
                    if (fl.type != Light::Directional) f.local_layer_mask |= fl.mask;
                }
            }
        }
        return;
    }

    f.epoch = ++g_epoch;
    f.local_epoch = 0;
    f.dirty_log_head = 0;
    f.content_epoch = ++g_content_epoch;
    f.plain_base = nullptr;
    f.plain_base_ver = 0;
    f.plain_base_main = -2;
    f.local_layer_mask = 0;
    f.dir_layer_mask = 0;
    f.multi_dir_layer_mask = 0;
    f.dir_cookie_layer_mask = 0;
    for (const FrameLight& fl : f.lights) {
        if (fl.type == Light::Directional) {
            f.multi_dir_layer_mask |= (f.dir_layer_mask & fl.mask);
            f.dir_layer_mask |= fl.mask;
            if (has_directional_cookie(fl)) f.dir_cookie_layer_mask |= fl.mask;
        } else {
            f.local_layer_mask |= fl.mask;
        }
    }

    if (!rs_changed) return;

    f.linear = lin;
    f.tex_dev = cur_dev;
    // Ambient, as RenderSettings has it: the shader's SH are linear, ShadeSH9 turns them back in gamma space.
    f.ambient = SHPoly{};
    auto lin3 = [](const Color& c, float k, float out[3]) {
        out[0] = srgb_to_linear(std::max(0.0f, c.r)) * k;
        out[1] = srgb_to_linear(std::max(0.0f, c.g)) * k;
        out[2] = srgb_to_linear(std::max(0.0f, c.b)) * k;
    };
    float sky[3], eq[3], gr[3];
    lin3(rs.ambient_sky, 1.0f, sky);
    lin3(rs.ambient_equator, 1.0f, eq);
    lin3(rs.ambient_ground, 1.0f, gr);
    switch (rs.ambient_mode) {
        case 1: f.ambient.add_trilight(sky, eq, gr); break;  // Trilight
        case 3: f.ambient.add_ambient(sky); break;           // Flat
        default: {  // Skybox, Custom: the probe, times the intensity multiplier (Unity's applies to it alone)
            float probe[27];
            for (int i = 0; i < 27; i++) probe[i] = rs.ambient_probe[i] * rs.ambient_intensity;
            f.ambient.add_unity_probe(probe);
            break;
        }
    }
    compute_ambient_colors(rs, lin, f.ambient_sky, f.ambient_equator, f.ambient_ground, f.lightmodel);
    f.sh_zero = true;
    for (int ch = 0; ch < 3; ch++)
        for (int i = 0; i < 9; i++) f.sh_zero = f.sh_zero && f.ambient.c[ch][i] == 0.0f;
    f.spot_cookie = cur_spot_cookie;
    f.spot_cookie_custom = cur_spot_cookie_custom;
    f.rs_snap.ambient_mode = rs.ambient_mode;
    f.rs_snap.ambient_sky = rs.ambient_sky;
    f.rs_snap.ambient_equator = rs.ambient_equator;
    f.rs_snap.ambient_ground = rs.ambient_ground;
    f.rs_snap.ambient_intensity = rs.ambient_intensity;
    std::memcpy(f.rs_snap.ambient_probe, rs.ambient_probe, sizeof(f.rs_snap.ambient_probe));
    f.rs_snap.spot_cookie_id = rs.spot_cookie_id;
    f.rs_snap.default_spot_cookie_id = rs.default_spot_cookie_id;
    f.rs_snap.spot_cookie = f.spot_cookie;
    f.rs_snap.spot_cookie_creation = f.spot_cookie ? f.spot_cookie->creation : 0;
    f.base_template = LightBlock{};
    f.ambient.to_shader(f.base_template.sh);
    std::memcpy(f.base_template.ambient_sky, f.ambient_sky, sizeof f.base_template.ambient_sky);
    std::memcpy(f.base_template.ambient_equator, f.ambient_equator, sizeof f.base_template.ambient_equator);
    std::memcpy(f.base_template.ambient_ground, f.ambient_ground, sizeof f.base_template.ambient_ground);
    std::memcpy(f.base_template.lightmodel_ambient, f.lightmodel, sizeof f.base_template.lightmodel_ambient);
}

FrameLights& frame_lights() {
    const Camera* cam = current_camera();
    // Gathered again for every camera render (lights may move, turn off or be disabled between two renders in a
    // frame: Camera.Render), and when a script changes a light or the ambient during one.
    if (g_frame.serial != g_camera_serial || g_frame.frame != frame_number() || g_frame.camera != cam ||
        g_frame.generation != g_lights_generation || g_frame.active_scene != player::active_scene_handle())
        gather(cam);
    return g_frame;
}

void fill_ambient(LightBlock& b, const FrameLights& f, const SHPoly& sh) {
    sh.to_shader(b.sh);
    std::memcpy(b.ambient_sky, f.ambient_sky, sizeof b.ambient_sky);
    std::memcpy(b.ambient_equator, f.ambient_equator, sizeof b.ambient_equator);
    std::memcpy(b.ambient_ground, f.ambient_ground, sizeof b.ambient_ground);
    std::memcpy(b.lightmodel_ambient, f.lightmodel, sizeof b.lightmodel_ambient);
}

inline void set_occlusion_mask_selector(LightBlock& b, const Light* light) {
    if (light && light->baking.mask_channel >= 0 && light->baking.mask_channel < 4) {
        b.occlusion_mask_selector[0] = light->baking.mask_channel == 0 ? 1.0f : 0.0f;
        b.occlusion_mask_selector[1] = light->baking.mask_channel == 1 ? 1.0f : 0.0f;
        b.occlusion_mask_selector[2] = light->baking.mask_channel == 2 ? 1.0f : 0.0f;
        b.occlusion_mask_selector[3] = light->baking.mask_channel == 3 ? 1.0f : 0.0f;
    } else {
        b.occlusion_mask_selector[0] = 1.0f;
        b.occlusion_mask_selector[1] = 0.0f;
        b.occlusion_mask_selector[2] = 0.0f;
        b.occlusion_mask_selector[3] = 0.0f;
    }
}

const LightBlock& add_block(FrameLights& f, FrameLight& fl) {
    if (fl.add_ready) {
        const Texture* eff_cookie = (fl.type == Light::Spot)     ? (fl.cookie ? fl.cookie : f.spot_cookie)
                                    : has_directional_cookie(fl) ? fl.cookie
#ifndef __vita__
                                    : (fl.type == Light::Point && fl.cookie && fl.cookie->texture_dimension() == 4)
                                                                 ? fl.cookie
#endif
                                                                 : nullptr;
        if (cookie_add_valid(fl, eff_cookie, f.tex_dev)) return fl.add;
        fl.add_ready = false;
    }
    LightBlock& b = fl.add;
    b = LightBlock{};
    ensure_textures();
    if (fl.type == Light::Directional) {
        b.light_pos[0] = fl.to_light.x;
        b.light_pos[1] = fl.to_light.y;
        b.light_pos[2] = fl.to_light.z;
        b.light_pos[3] = 0.0f;
        if (has_directional_cookie(fl)) {
            const Matrix4 m = directional_world_to_light(fl.world_to_local, fl.cookie_size_x, fl.cookie_size_y);
            std::memcpy(b.world_to_light, m.m, sizeof b.world_to_light);
            b.directional_cookie = true;
            b.cookie_id = fl.cookie->instance_id;
            b.pending_cookie = 0;
            if (gfx::Texture* g = fl.cookie->gpu()) {
                b.tex0 = g;
                b.tex0_alloc_id = g->alloc_id;
            }
            b.sampler0 = fl.cookie->sampler();
        } else {
            std::memcpy(b.world_to_light, fl.world_to_local.m, sizeof b.world_to_light);
        }
    } else {
        b.light_pos[0] = fl.pos.x;
        b.light_pos[1] = fl.pos.y;
        b.light_pos[2] = fl.pos.z;
        b.light_pos[3] = 1.0f;
#ifndef __vita__
        b.inverse_range = fl.range > 0.0f ? 1.0f / fl.range : 0.0f;
#endif
        if (fl.type == Light::Spot) {
            Matrix4* projected = nullptr;
#ifndef __vita__
            projected = &b.spot_projection;
#endif
            const Matrix4 m = spot_world_to_light(fl.world_to_local, fl.range, fl.spot_angle, projected);
            std::memcpy(b.world_to_light, m.m, sizeof b.world_to_light);
            Texture* cookie = fl.cookie ? fl.cookie : f.spot_cookie;
            static const bool defer = env_switch("RADICAL_DEFER_SPOT_COOKIE", false);
            b.tex0 = g_tex.spot.get();
            b.tex0_alloc_id = b.tex0 ? b.tex0->alloc_id : 0;
            b.cookie_id = cookie ? cookie->instance_id : 0;
            b.pending_cookie = 0;
            b.sampler0 = clamp_bilinear();
            if (defer && cookie && !fl.cookie && !f.spot_cookie_custom) {
                // Analytic spots and light grids can draw without ever sampling the scene's default cookie.
                b.pending_cookie = cookie->instance_id;
            } else if (cookie) {
                if (auto* g = cookie->gpu()) {
                    b.tex0 = g;
                    b.tex0_alloc_id = g->alloc_id;
                }
                b.sampler0 = spot_cookie_sampler(cookie);
            }
            b.tex_b0 = g_tex.attenuation.get();
            b.sampler_b0 = clamp_bilinear();
        } else {
            const float s = 1.0f / fl.range;
            const Matrix4 m = Matrix4::scale(s, s, s) * fl.world_to_local;
            std::memcpy(b.world_to_light, m.m, sizeof b.world_to_light);
            b.cookie_id = 0;
            b.pending_cookie = 0;
            b.tex0 = g_tex.attenuation.get();
            b.tex0_alloc_id = b.tex0 ? b.tex0->alloc_id : 0;
            b.sampler0 = clamp_bilinear();
#ifndef __vita__
            if (fl.cookie && fl.cookie->texture_dimension() == 4) {
                // A point cookie is sampled in the light's local direction. Distance
                // attenuation moves to the second texture, as for a projected spot.
                b.point_cookie = true;
                b.tex_b0 = b.tex0;
                b.sampler_b0 = b.sampler0;
                b.cookie_id = fl.cookie->instance_id;
                b.tex0 = nullptr;
                b.tex0_alloc_id = 0;
                b.sampler0 = fl.cookie->sampler();
            }
#endif
        }
    }
    b.light_color[0] = fl.color[0];
    b.light_color[1] = fl.color[1];
    b.light_color[2] = fl.color[2];
    b.light_color[3] = 1.0f;
    set_occlusion_mask_selector(b, fl.light);
    fill_ambient(b, f, f.ambient);
    b.version = next_block_version();
    fl.add_ready = true;
    return b;
}

// The base blocks of the last few renderers: one with the same contents keeps its version, so a draw plan rewrites
// its light constants only when they change, and consecutive single-pass lit sprites with matching base blocks batch.
constexpr int kBaseCache = 512;
constexpr int kBaseHashMask = 1023;
constexpr int16_t kBaseHtEmpty = -1;
constexpr int16_t kBaseHtTombstone = -2;
LightBlock g_base[kBaseCache];
uint64_t g_base_epoch[kBaseCache] = {};
uint64_t g_base_hash[kBaseCache] = {};
int16_t g_base_slot_bucket[kBaseCache];
int16_t g_base_ht[kBaseHashMask + 1];
uint64_t g_base_ht_epoch = 0;
int g_base_next = 0;

inline uint64_t hash_bytes64(uint64_t h, const void* ptr, size_t n) {
    const auto* p = static_cast<const uint8_t*>(ptr);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        std::memcpy(&v, p + i, 8);
        h = (h ^ v) * 0x100000001b3ull;
    }
    for (; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

inline uint64_t hash_base_block(const LightBlock& b) {
    // Only hash fields that vary across ForwardBase renderers within one FrameLights epoch
    // (skip constant world_to_light, unused vertex_colors[4..7], constant ambient_*, and textures).
    uint64_t h = 0xcbf29ce484222325ull;
    h = hash_bytes64(h, b.light_pos, sizeof(b.light_pos) + sizeof(b.light_color));
    h = hash_bytes64(h, b.pos_x,
                     sizeof(b.pos_x) + sizeof(b.pos_y) + sizeof(b.pos_z) + sizeof(b.atten4) +
                         sizeof(b.vertex_colors[0]) * 4);
    h = hash_bytes64(h, b.sh, sizeof(b.sh));
    h = hash_bytes64(h, b.occlusion_mask_selector, sizeof(b.occlusion_mask_selector));
    return h;
}

inline bool base_blocks_equal(const LightBlock& a, const LightBlock& b) {
    return std::memcmp(a.light_pos, b.light_pos, sizeof(a.light_pos) + sizeof(a.light_color)) == 0 &&
           std::memcmp(a.pos_x, b.pos_x,
                       sizeof(a.pos_x) + sizeof(a.pos_y) + sizeof(a.pos_z) + sizeof(a.atten4) +
                           sizeof(a.vertex_colors[0]) * 4) == 0 &&
           std::memcmp(a.sh, b.sh, sizeof(a.sh)) == 0 &&
           std::memcmp(a.occlusion_mask_selector, b.occlusion_mask_selector, sizeof(a.occlusion_mask_selector)) == 0;
}

const LightBlock* intern_base(const LightBlock& b, uint64_t epoch) {
    if (g_base_ht_epoch != epoch) {
        std::fill(std::begin(g_base_ht), std::end(g_base_ht), kBaseHtEmpty);
        std::fill(std::begin(g_base_slot_bucket), std::end(g_base_slot_bucket), kBaseHtEmpty);
        g_base_ht_epoch = epoch;
    }
    const uint64_t h = hash_base_block(b);
    uint32_t bucket = uint32_t(h ^ (h >> 32)) & kBaseHashMask;
    int32_t first_free = -1;
    for (int probe = 0; probe < 32; ++probe) {
        const int16_t idx = g_base_ht[bucket];
        if (idx == kBaseHtEmpty) {
            if (first_free < 0) first_free = int32_t(bucket);
            break;
        }
        if (idx == kBaseHtTombstone || g_base_epoch[idx] != epoch) {
            if (first_free < 0) first_free = int32_t(bucket);
        } else if (g_base_hash[idx] == h && base_blocks_equal(g_base[idx], b)) {
            return &g_base[idx];
        }
        bucket = (bucket + 1u) & kBaseHashMask;
    }
    const int slot = g_base_next;
    g_base_next = (g_base_next + 1) & (kBaseCache - 1);
    if (g_base_epoch[slot] == epoch) {
        const int16_t old_b = g_base_slot_bucket[slot];
        if (old_b >= 0 && g_base_ht[old_b] == slot) g_base_ht[old_b] = kBaseHtTombstone;
    }
    g_base[slot] = b;
    g_base[slot].version = next_block_version();
    g_base_epoch[slot] = epoch;
    g_base_hash[slot] = h;
    const uint32_t dst_b = (first_free >= 0) ? uint32_t(first_free) : (uint32_t(h ^ (h >> 32)) & kBaseHashMask);
    g_base_ht[dst_b] = int16_t(slot);
    g_base_slot_bucket[slot] = int16_t(dst_b);
    return &g_base[slot];
}

float dist2_point_aabb(const Vector3& p, const Vector3& c, const Vector3& e) {
    float d2 = 0.0f;
    const float pc[3] = {p.x, p.y, p.z}, cc[3] = {c.x, c.y, c.z}, ee[3] = {e.x, e.y, e.z};
    for (int i = 0; i < 3; i++) {
        const float lo = cc[i] - ee[i], hi = cc[i] + ee[i];
        const float v = pc[i] < lo ? lo - pc[i] : pc[i] > hi ? pc[i] - hi : 0.0f;
        d2 += v * v;
    }
    return d2;
}

}  // namespace

void LightBlock::resolve_cookie() const {
    // A later pass can still need the cookie even if the first program did not sample it,
    // and cold-LRU eviction or Texture2D::reinitialize() can release the GPU allocation
    // between gather() and draw-time binding in the same frame. Calling cookie->gpu()
    // uses the resident fast path while also refreshing last_used_frame so LRU eviction
    // cannot reclaim the cookie between binding and draw submission.
    const bool had_pending = pending_cookie != 0;
    const int32_t cid = had_pending ? pending_cookie : cookie_id;
    pending_cookie = 0;
    if (cid == 0) return;
    auto* cookie = fast_object_cast<Texture>(find_object(cid));
    if (directional_cookie
#ifndef __vita__
        || point_cookie
#endif
    ) {
        if (!cookie || cookie->is_destroyed()) {
            cookie_id = 0;
            tex0 = nullptr;
            tex0_alloc_id = 0;
            return;
        }
        tex0 = cookie->gpu();
        tex0_alloc_id = tex0 ? tex0->alloc_id : 0;
        sampler0 = cookie->sampler();
        return;
    }
    if (!cookie || cookie->is_destroyed()) {
        cookie_id = 0;
        if (!had_pending) {
            tex0 = g_tex.spot.get();
            tex0_alloc_id = tex0 ? tex0->alloc_id : 0;
            sampler0 = clamp_bilinear();
        }
        return;
    }
    if (gfx::Texture* g = cookie->gpu()) {
        tex0 = g;
        tex0_alloc_id = g->alloc_id;
        sampler0 = spot_cookie_sampler(cookie);
        return;
    }
    if (!had_pending) {
        tex0 = g_tex.spot.get();
        tex0_alloc_id = tex0 ? tex0->alloc_id : 0;
        sampler0 = clamp_bilinear();
    }
}

void set_light_target(const LightTarget* t) { g_target = t; }

void begin_camera_lighting() {
    ++g_camera_serial;
#ifndef __vita__
    // The light assignment cache can survive a camera change. Shadow maps cannot.
    for (auto& l : g_frame.lights) {
        l.add.shadow_depth = nullptr;
        l.add.spot_shadow_mask = 0;
    }
#endif
}

#ifndef __vita__
void forward_shadow_lights(uint32_t camera_mask, std::vector<ForwardShadowLight>& out) {
    out.clear();
    FrameLights& f = frame_lights();
    for (FrameLight& l : f.lights) {
        if ((l.type != Light::Spot && l.type != Light::Point) || !l.light->shadows || !(l.light->shadow_strength > 0) ||
            !(l.mask & camera_mask) || !l.light->rendering_layer_mask) continue;
        add_block(f, l);
        l.add.version = next_block_version();
        l.add.spot_shadow_mask = l.light->rendering_layer_mask;
        out.push_back({l.light, l.world_to_local, &l.add});
    }
}
#endif

const FrameAmbient& frame_ambient() {
    const int cur_frame = frame_number();
    const int32_t cur_scene = player::active_scene_handle();
    const bool lin = linear_space();
    if (g_ambient.value.version != 0 && g_ambient.serial == g_camera_serial && g_ambient.frame == cur_frame &&
        g_ambient.generation == g_lights_generation && g_ambient.active_scene == cur_scene &&
        g_ambient.linear == lin) {
        return g_ambient.value;
    }
    const RenderSettings& rs = active_render_settings();
    const bool changed =
        g_ambient.value.version == 0 || g_ambient.linear != lin ||
        std::memcmp(&g_ambient.sky, &rs.ambient_sky, sizeof(Color)) != 0 ||
        std::memcmp(&g_ambient.equator, &rs.ambient_equator, sizeof(Color)) != 0 ||
        std::memcmp(&g_ambient.ground, &rs.ambient_ground, sizeof(Color)) != 0;
    if (changed) {
        compute_ambient_colors(rs, lin, g_ambient.value.sky, g_ambient.value.equator, g_ambient.value.ground,
                               g_ambient.value.lightmodel);
        g_ambient.sky = rs.ambient_sky;
        g_ambient.equator = rs.ambient_equator;
        g_ambient.ground = rs.ambient_ground;
        g_ambient.value.version = ++g_ambient_version;
    }
    g_ambient.serial = g_camera_serial;
    g_ambient.frame = cur_frame;
    g_ambient.generation = g_lights_generation;
    g_ambient.active_scene = cur_scene;
    g_ambient.linear = lin;
    return g_ambient.value;
}

bool lighting_matters(uint8_t reads) {
    const FrameLights& f = frame_lights();
    if (!f.lights.empty()) return true;
    // Per-frame ambient colors are always bound via Builtins; only ambient SH (bit 2) needs a lit pass.
    return (reads & 2) && !f.sh_zero;
}

bool layer_has_local_lights(int layer) {
    const FrameLights& f = frame_lights();
    const uint32_t layer_bit = 1u << (uint32_t(layer) & 31u);
    return (f.local_layer_mask & layer_bit) != 0u;
}

bool layer_has_directional_add_lights(int layer) {
    const FrameLights& f = frame_lights();
    const uint32_t layer_bit = 1u << (uint32_t(layer) & 31u);
    return ((f.dir_cookie_layer_mask | f.multi_dir_layer_mask) & layer_bit) != 0u;
}

bool bounds_hit_local_light(int layer, uint32_t /*rendering_layer_mask*/, const Vector3& center,
                            const Vector3& extents) {
    const FrameLights& f = frame_lights();
    const uint32_t layer_bit = 1u << (uint32_t(layer) & 31u);
    if ((f.local_layer_mask & layer_bit) == 0u) return false;
    const Vector3 bmin{center.x - extents.x, center.y - extents.y, center.z - extents.z};
    const Vector3 bmax{center.x + extents.x, center.y + extents.y, center.z + extents.z};
    for (const FrameLight& l : f.lights) {
        if (l.type == Light::Directional) continue;
        if (!(l.mask & layer_bit)) continue;
        if (bmax.x < l.aabb_min.x || bmin.x > l.aabb_max.x || bmax.y < l.aabb_min.y || bmin.y > l.aabb_max.y ||
            bmax.z < l.aabb_min.z || bmin.z > l.aabb_max.z)
            continue;
        return true;
    }
    return false;
}
const LightTarget* light_target() { return g_target; }
uint64_t sprite_bounds_cache_hits_for_test() { return g_sprite_bounds_cache_hits; }
size_t active_light_count_for_test() { return g_active_lights.size(); }
uint64_t lighting_global_epoch_for_test() { return g_frame.epoch; }
uint64_t object_lights_cache_hits_for_test() { return g_object_lights_cache_hits; }

namespace detail {

ScopedSpriteBoundsCache::ScopedSpriteBoundsCache(const SpriteBoundsCacheContext* ctx)
    : saved_(g_sprite_bounds_ctx) {
    g_sprite_bounds_ctx = ctx;
}

ScopedSpriteBoundsCache::~ScopedSpriteBoundsCache() { g_sprite_bounds_ctx = saved_; }

}  // namespace detail

LightScissorResult forward_add_light_scissor(uint32_t light_index, const Matrix4& view, const Matrix4& proj_gpu,
                                             const Matrix4& vp, const gfx::Viewport& viewport, int target_w,
                                             int target_h, uint64_t gl_ver) {
    if (light_index >= g_frame.lights.size()) return {LightScissorKind::Full, {}};
    FrameLight& fl = g_frame.lights[light_index];
    if (fl.type == Light::Directional) return {LightScissorKind::Full, {}};
    if (fl.scissor_gl_ver == gl_ver && gl_ver != 0 && fl.scissor_tw == target_w && fl.scissor_th == target_h &&
        fl.scissor_vp.x == viewport.x && fl.scissor_vp.y == viewport.y && fl.scissor_vp.width == viewport.width &&
        fl.scissor_vp.height == viewport.height) {
        return fl.scissor_cached;
    }
    if (fl.type == Light::Spot) {
        fl.scissor_cached = project_spot_light_scissor(fl.pos, fl.right, fl.up, fl.fwd, fl.range, fl.spot_angle, vp,
                                                       viewport, target_w, target_h);
    } else {
        fl.scissor_cached = project_point_light_scissor(fl.pos, fl.range, view, proj_gpu, viewport, target_w, target_h);
    }
    fl.scissor_gl_ver = gl_ver;
    fl.scissor_vp = viewport;
    fl.scissor_tw = target_w;
    fl.scissor_th = target_h;
    return fl.scissor_cached;
}

namespace {

// Max half-extent (in world units) of a sprite considered "small" for single-pass light folding & SH overflow
// (characters, enemies, props, particles <= 5x5 world units; large floor/wall quads keep sharp scissored ForwardAdd pools).
constexpr float kOnePassSmallExtent = 2.5f;
// Point lights with range >= this threshold span entire rooms (scissor cannot clip them), so folding them into
// ForwardBase VERTEXLIGHT_ON saves full-screen ForwardAdd passes even on large background quads.
constexpr float kOnePassWidePointRange = 25.0f;

float spot_cookie_for_small_aabb(const FrameLight& fl, const Vector3& bc, const Vector3& be) {
    // A non-finite angle passes the conservative cull but has no analytic cookie.
    if (fl.cone.slope == 0) return 0.0f;
    const auto sample = [&](const Vector3& p) {
        return sample_spot(fl.pos, fl.right, fl.up, fl.fwd, fl.cone.slope, p);
    };
    const float c = sample(bc);
    if (c >= 0.99f) return c;
    // Also sample the 4 XY corners at half weight so a sprite entering a spotlight cone ramps in smoothly.
    const float corners[4] = {
        sample({bc.x - be.x, bc.y - be.y, bc.z}),
        sample({bc.x + be.x, bc.y - be.y, bc.z}),
        sample({bc.x - be.x, bc.y + be.y, bc.z}),
        sample({bc.x + be.x, bc.y + be.y, bc.z}),
    };
    const float max_corner = std::max(std::max(corners[0], corners[1]), std::max(corners[2], corners[3]));
    return std::max(c, 0.5f * max_corner);
}

}  // namespace

bool can_fold_wide_point_light(const Vector3& light_pos, float range, const Vector3& box_center,
                               const Vector3& box_extents) {
    if (!(range >= kOnePassWidePointRange)) return false;
    const Vector3 ext{std::fabs(box_extents.x), std::fabs(box_extents.y), std::fabs(box_extents.z)};
    if (std::max({ext.x, ext.y, ext.z}) > 0.5f * range) return false;
    const float dx = std::fabs(light_pos.x - box_center.x) + ext.x;
    const float dy = std::fabs(light_pos.y - box_center.y) + ext.y;
    const float dz = std::fabs(light_pos.z - box_center.z) + ext.z;
    const float limit = 0.85f * range;
    return dx * dx + dy * dy + dz * dz <= limit * limit;
}

const Light* prepass_shadow_light(uint32_t camera_mask, Light::Type type, Matrix4& world_to_light) {
    const FrameLight* best = nullptr;
    const FrameLights& f = frame_lights();
    for (const FrameLight& l : f.lights) {
        if (l.type != type || (l.light->shadows != 1 && l.light->shadows != 2) ||
            !(l.light->shadow_strength > 0) || !(l.mask & camera_mask) || !l.light->rendering_layer_mask) continue;
        if (type == Light::Spot && (!l.prepass_cotangent || f.spot_cookie_custom)) continue;
        if (!best || l.luminance > best->luminance) best = &l;
    }
    if (!best) return nullptr;
    // A directional light has orientation but no origin.
    world_to_light = best->world_to_local;
    if (type == Light::Directional) world_to_light.m[12] = world_to_light.m[13] = world_to_light.m[14] = 0;
    return best->light;
}

void prepass_point_shadow_lights(uint32_t camera_mask, std::vector<PointShadowCandidate>& out) {
    out.clear();
    const FrameLights& f = frame_lights();
    for (const FrameLight& l : f.lights) {
        if (l.type != Light::Point || (l.light->shadows != 1 && l.light->shadows != 2) ||
            !(l.light->shadow_strength > 0) || !(l.range > 0) || !(l.mask & camera_mask) ||
            !l.light->rendering_layer_mask)
            continue;
        out.push_back({l.light, l.pos, l.range, l.luminance});
    }
}

const LightBlock* prepass_lights_view(const std::vector<PrepassLight>*& out_lights, bool want_lights,
                                      const Light* sun, const Light* spot,
                                      const Light* const* points, int point_count, bool include_main_directional,
                                      uint64_t* out_lights_ver) {
    static const std::vector<PrepassLight> kEmptyLights;
    out_lights = &kEmptyLights;
    if (out_lights_ver) *out_lights_ver = 0;
    const FrameLights& f = frame_lights();
    const Renderer* r = g_target ? g_target->renderer : nullptr;
    const int layer = r && r->game_object ? r->game_object->layer : g_target ? g_target->layer : 0;
    const uint32_t layer_bit = 1u << (uint32_t(layer) & 31u);
    const uint32_t rendering_mask = r ? r->rendering_layer_mask : 1;
    const bool receive = r ? r->receive_shadows : g_target && g_target->receive_shadows;

    struct PrepassCache {
        uint64_t content_epoch = 0;
        uint64_t serial = 0;
        int64_t frame = -1;
        uint64_t generation = 0;
        int layer = 0;
        uint32_t rendering_mask = 0;
        bool receive = false;
        bool include_main_directional = false;
        bool has_lights = false;
        const Light* sun = nullptr;
        const Light* spot = nullptr;
        int point_count = 0;
        const Light* points[8]{};
        std::vector<PrepassLight> lights;
        uint64_t lights_ver = 0;
        const LightBlock* block = nullptr;
        uint64_t block_ver = 0;
        uint64_t ambient_epoch = 0;
        const LightBlock* ambient = nullptr;
        uint64_t ambient_ver = 0;
    };
    static PrepassCache cache;
    static std::vector<PrepassLight> uncached_lights;
    const bool pts_fit = point_count >= 0 && point_count <= 8;
    if (pts_fit && f.epoch != 0 && cache.content_epoch == f.content_epoch && cache.serial == f.serial &&
        cache.frame == f.frame && cache.generation == f.generation && cache.layer == layer &&
        cache.rendering_mask == rendering_mask && (!want_lights || cache.receive == receive) &&
        cache.include_main_directional == include_main_directional && (!want_lights || cache.has_lights) &&
        (!want_lights || (cache.sun == sun && cache.spot == spot && cache.point_count == point_count)) &&
        cache.block && cache.block->version == cache.block_ver) {
        bool same_pts = true;
        if (want_lights) {
            for (int i = 0; i < point_count; ++i) {
                if (cache.points[i] != points[i]) {
                    same_pts = false;
                    break;
                }
            }
        }
        if (same_pts) {
            if (want_lights) {
                out_lights = &cache.lights;
                if (out_lights_ver) *out_lights_ver = cache.lights_ver;
            }
            return cache.block;
        }
    }

    std::vector<PrepassLight>* dst_lights = nullptr;
    if (want_lights) {
        dst_lights = (pts_fit && f.epoch != 0) ? &cache.lights : &uncached_lights;
        dst_lights->clear();
    }
    const FrameLight* best_dir = nullptr;
    for (const FrameLight& l : f.lights) {
        if (!(l.mask & layer_bit) || !(l.light->rendering_layer_mask & rendering_mask)) continue;
        if (include_main_directional && l.type == Light::Directional &&
            (!best_dir || l.luminance > best_dir->luminance)) {
            best_dir = &l;
        }
        if (!want_lights) continue;
        Vector4 cone{};
        if (l.type == Light::Spot) {
            if (!l.prepass_cotangent || f.spot_cookie_custom) continue;
            cone = {l.fwd.x, l.fwd.y, l.fwd.z, l.prepass_cotangent};
        }
        const bool local = l.type != Light::Directional;
        const Vector3& v = local ? l.pos : l.to_light;
        float strength = 0;
        if (receive) {
            if (sun == l.light || spot == l.light) {
                strength = std::clamp(l.light->shadow_strength, 0.0f, 1.0f);
            } else if (l.type == Light::Point && points) {
                for (int slot = 0; slot < point_count; ++slot) {
                    if (points[slot] == l.light) {
                        strength = std::clamp(l.light->shadow_strength, 0.0f, 1.0f);
                        cone.x = float(slot);
                        break;
                    }
                }
            }
        }
        dst_lights->push_back({{v.x, v.y, v.z, local ? 1.0f / (l.range * l.range) : 0.0f},
                               {l.color[0], l.color[1], l.color[2], strength}, cone});
    }
    const LightBlock* result = nullptr;
    if (include_main_directional && best_dir) {
        LightBlock block;
        fill_ambient(block, f, f.ambient);
        block.light_pos[0] = best_dir->to_light.x;
        block.light_pos[1] = best_dir->to_light.y;
        block.light_pos[2] = best_dir->to_light.z;
        block.light_pos[3] = 0.0f;
        block.light_color[0] = best_dir->color[0];
        block.light_color[1] = best_dir->color[1];
        block.light_color[2] = best_dir->color[2];
        block.light_color[3] = 1.0f;
        set_occlusion_mask_selector(block, best_dir->light);
        result = intern_base(block, f.epoch);
    } else if (f.epoch != 0 && cache.ambient_epoch == f.epoch && cache.ambient &&
               cache.ambient->version == cache.ambient_ver) {
        result = cache.ambient;
    } else {
        LightBlock block;
        fill_ambient(block, f, f.ambient);
        result = intern_base(block, f.epoch);
        cache.ambient_epoch = f.epoch;
        cache.ambient = result;
        cache.ambient_ver = result ? result->version : 0;
    }
    if (pts_fit && f.epoch != 0) {
        cache.content_epoch = f.content_epoch;
        cache.serial = f.serial;
        cache.frame = f.frame;
        cache.generation = f.generation;
        cache.layer = layer;
        cache.rendering_mask = rendering_mask;
        cache.receive = receive;
        cache.include_main_directional = include_main_directional;
        cache.has_lights = want_lights;
        cache.sun = sun;
        cache.spot = spot;
        cache.point_count = point_count;
        for (int i = 0; i < point_count; ++i) cache.points[i] = points[i];
        cache.block = result;
        cache.block_ver = result ? result->version : 0;
        if (want_lights) {
            static uint64_t next_lights_ver = 1;
            cache.lights_ver = next_lights_ver++;
        }
    }
    if (want_lights) {
        out_lights = dst_lights;
        if (out_lights_ver) *out_lights_ver = (dst_lights == &cache.lights) ? cache.lights_ver : 0;
    }
    return result;
}

const LightBlock* prepass_lights(std::vector<PrepassLight>* lights, const Light* sun, const Light* spot,
                                 const Light* const* points, int point_count, bool include_main_directional) {
    const std::vector<PrepassLight>* view = nullptr;
    const LightBlock* block =
        prepass_lights_view(view, lights != nullptr, sun, spot, points, point_count, include_main_directional);
    if (lights) *lights = *view;
    return block;
}

uint64_t prepass_light_signature(int layer, uint32_t rendering_layer_mask, bool receive_shadows,
                                 const Light* sun, const Light* spot,
                                 const Light* const* points, int point_count) {
    const FrameLights& f = frame_lights();
    const uint32_t layer_bit = 1u << (uint32_t(layer) & 31u);
    uint64_t hash = 0;
    bool any = false;
    for (size_t i = 0; i < f.lights.size(); ++i) {
        const FrameLight& l = f.lights[i];
        if (!(l.mask & layer_bit) || !(l.light->rendering_layer_mask & rendering_layer_mask)) continue;
        if (l.type == Light::Spot && (!l.prepass_cotangent || f.spot_cookie_custom)) continue;
        if (!any) {
            hash = 14695981039346656037ull;
            any = true;
        }
        uint64_t entry = uint64_t(i) << 1;
        if (receive_shadows) {
            bool shadowed = (sun == l.light || spot == l.light);
            if (!shadowed && l.type == Light::Point && points) {
                for (int slot = 0; slot < point_count; ++slot) {
                    if (points[slot] == l.light) {
                        shadowed = true;
                        break;
                    }
                }
            }
            if (shadowed) entry |= 1ull;
        }
        hash ^= entry;
        hash *= 1099511628211ull;
    }
    return any ? (hash ? hash : 1ull) : 0ull;
}

const ObjectLights& object_lights(OnePassLightMode onepass) {
    static ObjectLights out;
    static std::vector<LightCandidate> cands;
    static LightAssignment assign;
    static std::vector<const LightBlock*> add_blocks;
    static std::vector<AddKind> add_kinds;
    static LightBlock base;
    FrameLights& f = frame_lights();

    const LightTarget* t = g_target;
    int32_t layer = 0;
    bool have_bounds = false;
    Vector3 bc{0, 0, 0}, be{0, 0, 0};
    const Renderer* r = t ? t->renderer : nullptr;
    const bool live_r = r && !r->is_destroyed();
    if (live_r) {
        layer = r->game_object ? r->game_object->layer : 0;
    } else if (t) {
        layer = t->layer;
    }

    // 1-entry cache: eliminates duplicate object_lights() evaluation when sprite batch lookahead
    // inspects sr0 and then immediately falls through to draw_sprite_renderer(sr0) -> draw_lit().
    struct LastObjectLights {
        uint64_t content_epoch = 0;
        uint64_t tgen = 0;
        uint64_t ui_tgen = 0;
        uint64_t lgen = 0;
        uint64_t mesh_epoch = 0;
        const Renderer* r = nullptr;
        uint64_t r_creation = 0;
        const Sprite* sp = nullptr;
        uint32_t sbv = 0;
        int32_t layer = 0;
        OnePassLightMode onepass = OnePassLightMode::Off;
        uint8_t flip_dm = 0;
        Vector2 size{0, 0};
        int32_t plc = 0;
        uint64_t base_ver = 0;
    };
    static LastObjectLights last_ol;
    const SpriteRenderer* sr = live_r ? fast_object_cast<SpriteRenderer>(r) : nullptr;
    const MeshRenderer* mr = (!sr && live_r) ? fast_object_cast<MeshRenderer>(r) : nullptr;
    const bool cacheable = live_r && !r->has_custom_bounds;
    const uint64_t cur_tgen = cacheable ? transform_change_generation() : 0;
    const uint64_t cur_ui_tgen = cacheable ? ui_transform_change_generation() : 0;
    const uint64_t cur_mesh_epoch = mr ? mesh_cull_epoch() : 0;
    const Sprite* cur_sp = sr ? sr->sprite : nullptr;
    const uint32_t cur_sbv = (cur_sp && !cur_sp->is_destroyed()) ? cur_sp->bounds_ver : 0;
    const uint8_t cur_flip_dm =
        sr ? uint8_t((sr->flip_x ? 1u : 0u) | (sr->flip_y ? 2u : 0u) | (uint32_t(sr->draw_mode & 3) << 2)) : 0;
    const Vector2 cur_size = sr ? sr->size : Vector2{0, 0};
    const int32_t plc = pixel_light_count();
    if (cacheable && last_ol.content_epoch == f.content_epoch && last_ol.r == r && last_ol.r_creation == r->creation &&
        last_ol.onepass == onepass && last_ol.tgen == cur_tgen && last_ol.ui_tgen == cur_ui_tgen &&
        last_ol.lgen == g_lights_generation && last_ol.mesh_epoch == cur_mesh_epoch && last_ol.layer == layer &&
        last_ol.sp == cur_sp && last_ol.sbv == cur_sbv && last_ol.flip_dm == cur_flip_dm &&
        last_ol.size.x == cur_size.x && last_ol.size.y == cur_size.y && last_ol.plc == plc &&
        (!out.base || out.base->version == last_ol.base_ver)) {
        return out;
    }
    auto record_last_ol = [&](uint64_t base_ver, bool has_base) {
        if (cacheable && has_base) {
            last_ol = {f.content_epoch, cur_tgen, cur_ui_tgen, g_lights_generation, cur_mesh_epoch, r, r->creation,
                       cur_sp, cur_sbv, layer, onepass, cur_flip_dm, cur_size, plc, base_ver};
        } else {
            last_ol.content_epoch = 0;
            last_ol.r = nullptr;
        }
    };

    // Fast path for layers with no local (point/spot) lights and no bounds-dependent directional
    // folding: lighting depends solely on (epoch, plc, onepass, layer), independent of object bounds.
    const uint32_t layer_idx = uint32_t(layer) & 31u;
    const uint32_t layer_bit = 1u << layer_idx;
    const bool any_local_on_layer = (f.local_layer_mask & layer_bit) != 0;
    const bool dir_only_bounds_free =
        !any_local_on_layer && (onepass == OnePassLightMode::Off || (f.multi_dir_layer_mask & layer_bit) == 0);
    constexpr uint32_t kOlMaxAdd = 16;
    struct DirOnlyCacheEntry {
        uint64_t epoch = 0;
        int32_t plc = 0;
        OnePassLightMode onepass = OnePassLightMode::Off;
        const LightBlock* base_ptr = nullptr;
        uint64_t base_ver = 0;
        bool vertex_lights = false;
        bool has_demoted_local = false;
        uint32_t add_count = 0;
        const LightBlock* add[kOlMaxAdd] = {};
        AddKind add_kind[kOlMaxAdd] = {};
        uint32_t add_idx[kOlMaxAdd] = {};
    };
    static DirOnlyCacheEntry dir_only_cache[32];
    if (dir_only_bounds_free) {
        const DirOnlyCacheEntry& de = dir_only_cache[layer_idx];
        if (de.epoch == f.epoch && de.plc == plc && de.onepass == onepass && de.base_ptr &&
            de.base_ptr->version == de.base_ver) {
            out.base = de.base_ptr;
            out.vertex_lights = de.vertex_lights;
            out.has_demoted_local = de.has_demoted_local;
            out.add_count = de.add_count;
            if (de.add_count > 0) {
                out.add = de.add;
                out.add_kind = de.add_kind;
                out.add_light_index = de.add_idx;
            } else {
                out.add = nullptr;
                out.add_kind = nullptr;
                out.add_light_index = nullptr;
            }
            record_last_ol(de.base_ver, true);
            return out;
        }
    }

    // 512-entry 2-way set-associative cache (256 sets x 2 ways) keyed by (epoch, plc, onepass, layer, world bounds):
    // static sprites and meshes hit across frames even when unrelated bounded local lights move or change, as long
    // as the object's world AABB does not intersect any changed local light's old or new world AABB.
    constexpr size_t kOlCacheSets = 256;
    constexpr size_t kOlCacheWays = 2;
    constexpr size_t kOlCacheSize = kOlCacheSets * kOlCacheWays;
    struct OlCacheEntry {
        uint64_t epoch = 0;
        uint64_t local_epoch = 0;
        uint64_t dirty_cursor = 0;
        int32_t plc = 0;
        OnePassLightMode onepass = OnePassLightMode::Off;
        int32_t layer = 0;
        Vector3 bc{0, 0, 0}, be{0, 0, 0};
        const LightBlock* base_ptr = nullptr;
        uint64_t base_ver = 0;
        bool vertex_lights = false;
        bool has_demoted_local = false;
        uint32_t add_count = 0;
        const LightBlock* add[kOlMaxAdd] = {};
        AddKind add_kind[kOlMaxAdd] = {};
        uint32_t add_idx[kOlMaxAdd] = {};
    };
    static OlCacheEntry ol_cache[kOlCacheSize];
    static uint8_t ol_lru[kOlCacheSets] = {};

    bool bounds_known = false;
    Vector3 bmin{0, 0, 0}, bmax{0, 0, 0};
    size_t ol_set = kOlCacheSets;
    int ol_matched_way = -1;
    const bool cached_world_bounds =
        cacheable && ((sr && try_cached_sprite_world_bounds(sr, bc, be)) ||
                      (mr && try_cached_mesh_world_bounds(mr, bc, be)));
    if (cached_world_bounds) {
        bounds_known = true;
        have_bounds = true;
    } else if (live_r && any_local_on_layer) {
        r->compute_world_bounds(bc, be);
        bounds_known = true;
        have_bounds = true;
    }
    if (live_r && have_bounds) {
        const float ex = std::fabs(be.x), ey = std::fabs(be.y), ez = std::fabs(be.z);
        bmin = {bc.x - ex, bc.y - ey, bc.z - ez};
        bmax = {bc.x + ex, bc.y + ey, bc.z + ez};
        // Mix instance_id before masking: persistent scene IDs step by 2, so raw masking leaves half the sets unused.
        ol_set = size_t((uint32_t(r->instance_id) * 2654435761u) >> 24) & (kOlCacheSets - 1u);
        for (size_t w = 0; w < kOlCacheWays; ++w) {
            OlCacheEntry& ce = ol_cache[ol_set * kOlCacheWays + w];
            if (ce.epoch != f.epoch || ce.plc != plc || ce.onepass != onepass || ce.layer != layer) continue;
            if (ce.bc.x != bc.x || ce.bc.y != bc.y || ce.bc.z != bc.z || ce.be.x != be.x || ce.be.y != be.y ||
                ce.be.z != be.z)
                continue;
            ol_matched_way = int(w);
            if (!ce.base_ptr || ce.base_ptr->version != ce.base_ver) continue;
            if (ce.local_epoch != f.local_epoch) {
                const uint64_t pending = f.dirty_log_head - ce.dirty_cursor;
                if (pending > FrameLights::kDirtyLocalCap) continue;
                bool touched = false;
                for (uint64_t k = 0; k < pending; ++k) {
                    const DirtyLocalRegion& dr =
                        f.dirty_log[(ce.dirty_cursor + k) & (FrameLights::kDirtyLocalCap - 1)];
                    if (!(dr.layer_mask & layer_bit)) continue;
                    if (aabb_may_overlap(bmin, bmax, dr.old_min, dr.old_max) ||
                        aabb_may_overlap(bmin, bmax, dr.new_min, dr.new_max)) {
                        touched = true;
                        break;
                    }
                }
                if (touched) continue;
                // Advance cursor so subsequent frames only inspect newly-changed local lights.
                ce.local_epoch = f.local_epoch;
                ce.dirty_cursor = f.dirty_log_head;
            }
            ol_lru[ol_set] = uint8_t(w ^ 1u);
            ++g_object_lights_cache_hits;
            out.base = ce.base_ptr;
            out.vertex_lights = ce.vertex_lights;
            out.has_demoted_local = ce.has_demoted_local;
            out.add_count = ce.add_count;
            if (ce.add_count > 0) {
                out.add = ce.add;
                out.add_kind = ce.add_kind;
                out.add_light_index = ce.add_idx;
            } else {
                out.add = nullptr;
                out.add_kind = nullptr;
                out.add_light_index = nullptr;
            }
            record_last_ol(ce.base_ver, true);
            return out;
        }
    }

    out = ObjectLights{};
    cands.clear();
    for (uint32_t i = 0; i < f.lights.size(); i++) {
        FrameLight& fl = f.lights[i];
        if (!(fl.mask & layer_bit)) continue;
        float importance = fl.luminance;
        if (fl.type != Light::Directional) {
            if (!any_local_on_layer) continue;
            if (!bounds_known) {
                bounds_known = true;
                if (live_r) {
                    if (!sr || !try_cached_sprite_world_bounds(sr, bc, be)) {
                        r->compute_world_bounds(bc, be);
                    }
                    have_bounds = true;
                } else if (t && t->bounds) {
                    t->bounds(t->ctx, bc, be);
                    have_bounds = true;
                }
                if (have_bounds) {
                    const float ex = std::fabs(be.x), ey = std::fabs(be.y), ez = std::fabs(be.z);
                    bmin = {bc.x - ex, bc.y - ey, bc.z - ez};
                    bmax = {bc.x + ex, bc.y + ey, bc.z + ez};
                }
            }
            if (!have_bounds) continue;  // no renderer and no bounds: only directional lights reach it
            if (bmax.x < fl.aabb_min.x || bmin.x > fl.aabb_max.x || bmax.y < fl.aabb_min.y ||
                bmin.y > fl.aabb_max.y || bmax.z < fl.aabb_min.z || bmin.z > fl.aabb_max.z)
                continue;
            const float d2 = dist2_point_aabb(fl.pos, bc, be);
            if (d2 > fl.range_sq) continue;
            if (fl.type == Light::Spot) {
                if (!intersects_spot(fl.cone, fl.pos, fl.right, fl.up, fl.fwd, fl.range, fl.spot_angle,
                                     fl.cookie != nullptr || f.spot_cookie_custom, bc, be))
                    continue;
            }
            // The bounds already established reach. Rank by the vertex attenuation at
            // the centre, without the pixel lookup's range cutoff. Otherwise bright,
            // local lights on a large mesh tie at zero and spill across it as vertex lights.
            const float cx = bc.x - fl.pos.x, cy = bc.y - fl.pos.y, cz = bc.z - fl.pos.z;
            importance /= 1.0f + fl.vertex_atten * (cx * cx + cy * cy + cz * cz);
        }
        LightCandidate c;
        c.type = fl.type;
        c.render_mode = fl.render_mode;
        c.importance = importance;
        c.index = i;
        c.has_cookie = has_directional_cookie(fl);
        cands.push_back(c);
    }
    assign_lights(cands.data(), cands.size(), plc, assign);

    // The base pass: the main directional light, the vertex/single-pass lights, and the rest in the spherical harmonics.
    struct Pass0Light {
        uint32_t index;
        float scale;
    };
    Pass0Light pass0[4];
    size_t pass0_n = 0;

    static std::vector<uint32_t> unfolded;
    static std::vector<Pass0Light> extra_sh;
    unfolded.clear();
    extra_sh.clear();

    const Vector3 ext{std::fabs(be.x), std::fabs(be.y), std::fabs(be.z)};
    const bool is_small = have_bounds && std::max({ext.x, ext.y, ext.z}) <= kOnePassSmallExtent;

    const bool fold = onepass != OnePassLightMode::Off;
    if (fold) {
        for (uint32_t li : assign.pixel) {
            const FrameLight& p = f.lights[li];
            if (p.type == Light::Point && !p.cookie) {
                const bool fold_point = is_small || (have_bounds && can_fold_wide_point_light(p.pos, p.range, bc, ext));
                if (pass0_n < 4 && fold_point) {
                    pass0[pass0_n++] = {li, 1.0f};
                } else if (is_small) {
                    extra_sh.push_back({li, 1.0f});
                } else {
                    unfolded.push_back(li);
                }
            } else if (p.type == Light::Spot && !p.cookie && !f.spot_cookie_custom) {
                if (is_small) {
                    const float sc = spot_cookie_for_small_aabb(p, bc, ext);
                    if (sc > 1e-4f) {
                        if (pass0_n < 4) pass0[pass0_n++] = {li, sc};
                        else extra_sh.push_back({li, sc});
                    }
                } else {
                    unfolded.push_back(li);
                }
            } else if (p.type == Light::Directional && !has_directional_cookie(p)) {
                if (is_small) extra_sh.push_back({li, 1.0f});
                else unfolded.push_back(li);
            } else {
                unfolded.push_back(li);
            }
        }
        for (uint32_t li : assign.vertex) {
            if (pass0_n < 4) pass0[pass0_n++] = {li, 1.0f};
            else extra_sh.push_back({li, 1.0f});
        }
    } else {
        for (size_t k = 0; k < assign.vertex.size() && pass0_n < 4; k++) pass0[pass0_n++] = {assign.vertex[k], 1.0f};
    }
    const auto& remain_pixel = fold ? unfolded : assign.pixel;

    // Moving bounds can miss the object cache while selecting exactly the same
    // ordered vertex lights. Only reuse the packed base if no SH contribution
    // depends on the object centre. Local changes also advance content_epoch.
    struct VertexBase {
        uint64_t epoch = 0;
        int32_t main = -1;
        size_t count = 0;
        Pass0Light lights[4]{};
        const LightBlock* block = nullptr;
        uint64_t version = 0;
    };
    static VertexBase previous;
    const bool vertex_only = pass0_n && assign.sh.empty() && extra_sh.empty();
    auto same_vertex_base = [&] {
        if (previous.epoch != f.content_epoch || previous.main != assign.main || previous.count != pass0_n ||
            !previous.block || previous.block->version != previous.version)
            return false;
        for (size_t k = 0; k < pass0_n; ++k)
            if (previous.lights[k].index != pass0[k].index || !float_eq_bits(previous.lights[k].scale, pass0[k].scale))
                return false;
        return true;
    };

    bool demoted_local = (pass0_n > 0);
    if (pass0_n == 0 && assign.sh.empty() && extra_sh.empty()) {
        if (f.plain_base && f.plain_base_main == assign.main && f.plain_base->version == f.plain_base_ver) {
            // Fast path: ambient + main directional only (no vertex/SH lights); reuse cached LightBlock directly.
            out.base = f.plain_base;
        } else {
            base = f.base_template;
            if (assign.main >= 0) {
                const FrameLight& m = f.lights[size_t(assign.main)];
                base.light_pos[0] = m.to_light.x;
                base.light_pos[1] = m.to_light.y;
                base.light_pos[2] = m.to_light.z;
                base.light_pos[3] = 0.0f;
                std::memcpy(base.light_color, m.color, sizeof m.color);
                base.light_color[3] = 1.0f;
                set_occlusion_mask_selector(base, m.light);
            }
            out.base = intern_base(base, f.epoch);
            f.plain_base = out.base;
            f.plain_base_ver = out.base->version;
            f.plain_base_main = assign.main;
        }
    } else if (vertex_only && same_vertex_base()) {
        out.base = previous.block;
    } else {
        base = f.base_template;
        if (assign.main >= 0) {
            const FrameLight& m = f.lights[size_t(assign.main)];
            base.light_pos[0] = m.to_light.x;
            base.light_pos[1] = m.to_light.y;
            base.light_pos[2] = m.to_light.z;
            base.light_pos[3] = 0.0f;
            std::memcpy(base.light_color, m.color, sizeof m.color);
            base.light_color[3] = 1.0f;
            set_occlusion_mask_selector(base, m.light);
        }
        for (size_t k = 0; k < pass0_n; k++) {
            const FrameLight& v = f.lights[pass0[k].index];
            const float sc = pass0[k].scale;
            base.pos_x[k] = v.pos.x;
            base.pos_y[k] = v.pos.y;
            base.pos_z[k] = v.pos.z;
            base.atten4[k] = v.vertex_atten;
            base.vertex_colors[k][0] = v.color[0] * sc;
            base.vertex_colors[k][1] = v.color[1] * sc;
            base.vertex_colors[k][2] = v.color[2] * sc;
            base.vertex_colors[k][3] = 0.0f;
        }
        if (!assign.sh.empty() || !extra_sh.empty()) {
            SHPoly sh = f.ambient;
            auto fold_sh = [&](uint32_t li, float scale) {
                const FrameLight& s = f.lights[li];
                if (s.type == Light::Directional) {
                    const float rgb[3] = {s.color_linear[0] * scale, s.color_linear[1] * scale,
                                          s.color_linear[2] * scale};
                    sh.add_directional(s.to_light, rgb);
                } else {
                    Vector3 d{s.pos.x - bc.x, s.pos.y - bc.y, s.pos.z - bc.z};
                    const float len2 = d.x * d.x + d.y * d.y + d.z * d.z;
                    const float atten = light_attenuation(len2 / (s.range * s.range)) * scale;
                    if (atten <= 0.0f) return;
                    const float inv = len2 > 0.0f ? 1.0f / std::sqrt(len2) : 0.0f;
                    d = {d.x * inv, d.y * inv, d.z * inv};
                    if (len2 <= 0.0f) d = {0, 0, -1};
                    const float rgb[3] = {s.color_linear[0] * atten, s.color_linear[1] * atten,
                                          s.color_linear[2] * atten};
                    sh.add_directional(d, rgb);
                }
            };
            for (uint32_t li : assign.sh) {
                if (f.lights[li].type != Light::Directional) demoted_local = true;
                if (onepass != OnePassLightMode::Off && is_small && f.lights[li].type == Light::Spot &&
                    !f.lights[li].cookie && !f.spot_cookie_custom) {
                    const float sc = spot_cookie_for_small_aabb(f.lights[li], bc, ext);
                    if (sc > 1e-4f) fold_sh(li, sc);
                } else {
                    fold_sh(li, 1.0f);
                }
            }
            for (const Pass0Light& ex : extra_sh) {
                if (f.lights[ex.index].type != Light::Directional) demoted_local = true;
                fold_sh(ex.index, ex.scale);
            }
            sh.to_shader(base.sh);
        }
        out.base = intern_base(base, f.epoch);
        if (vertex_only) {
            previous.epoch = f.content_epoch;
            previous.main = assign.main;
            previous.count = pass0_n;
            std::copy_n(pass0, pass0_n, previous.lights);
            previous.block = out.base;
            previous.version = out.base->version;
        }
    }
    out.vertex_lights = pass0_n > 0;
    out.has_demoted_local = demoted_local;

    add_blocks.clear();
    add_kinds.clear();
    for (uint32_t li : remain_pixel) {
        FrameLight& p = f.lights[li];
        const LightBlock& lb = add_block(f, p);
        add_blocks.push_back(&lb);
#ifndef __vita__
        if (lb.point_cookie) {
            add_kinds.push_back(AddKind::PointCookie);
            continue;
        }
#endif
        add_kinds.push_back(lb.directional_cookie                                        ? AddKind::DirectionalCookie
                            : p.type == Light::Directional                               ? AddKind::Directional
                            : p.type == Light::Spot && (p.cookie || f.spot_cookie_custom) ? AddKind::SpotCookie
                            : p.type == Light::Spot                                      ? AddKind::Spot
                                                                                         : AddKind::Point);
    }
    out.add_count = uint32_t(add_blocks.size());
    out.add = add_blocks.data();
    out.add_kind = add_kinds.data();
    out.add_light_index = remain_pixel.data();
    if (dir_only_bounds_free && out.add_count <= kOlMaxAdd && out.base) {
        DirOnlyCacheEntry& de = dir_only_cache[layer_idx];
        de.epoch = f.epoch;
        de.plc = plc;
        de.onepass = onepass;
        de.base_ptr = out.base;
        de.base_ver = out.base->version;
        de.vertex_lights = out.vertex_lights;
        de.has_demoted_local = out.has_demoted_local;
        de.add_count = out.add_count;
        for (uint32_t k = 0; k < out.add_count; ++k) {
            de.add[k] = out.add[k];
            de.add_kind[k] = out.add_kind[k];
            de.add_idx[k] = out.add_light_index[k];
        }
    }
    if (ol_set < kOlCacheSets && out.add_count <= kOlMaxAdd && out.base) {
        const size_t base_slot = ol_set * kOlCacheWays;
        size_t way = ol_lru[ol_set] & 1u;
        if (ol_matched_way >= 0) way = size_t(ol_matched_way);
        else if (ol_cache[base_slot].epoch != f.epoch) way = 0;
        else if (ol_cache[base_slot + 1].epoch != f.epoch) way = 1;
        ol_lru[ol_set] = uint8_t(way ^ 1u);
        OlCacheEntry& ce = ol_cache[base_slot + way];
        ce.epoch = f.epoch;
        ce.local_epoch = f.local_epoch;
        ce.dirty_cursor = f.dirty_log_head;
        ce.plc = plc;
        ce.onepass = onepass;
        ce.layer = layer;
        ce.bc = bc;
        ce.be = be;
        ce.base_ptr = out.base;
        ce.base_ver = out.base->version;
        ce.vertex_lights = out.vertex_lights;
        ce.has_demoted_local = out.has_demoted_local;
        ce.add_count = out.add_count;
        for (uint32_t k = 0; k < out.add_count; ++k) {
            ce.add[k] = out.add[k];
            ce.add_kind[k] = out.add_kind[k];
            ce.add_idx[k] = out.add_light_index[k];
        }
    }
    record_last_ol(out.base ? out.base->version : 0, out.base != nullptr);
    return out;
}

bool layer_shared_grid_lights(const ObjectLights& ol, ObjectLights& out) {
    if (ol.vertex_lights || ol.has_demoted_local || ol.add_count < 2 || ol.add_count > 32) return false;
    const LightTarget* t = g_target;
    const Renderer* r = t ? t->renderer : nullptr;
    const int32_t layer = (r && !r->is_destroyed()) ? (r->game_object ? r->game_object->layer : 0) : (t ? t->layer : 0);
    const uint32_t layer_bit = 1u << (uint32_t(layer) & 31u);
    FrameLights& f = frame_lights();
    static std::vector<const LightBlock*> blocks;
    static std::vector<AddKind> kinds;
    static std::vector<uint32_t> indices;
    blocks.clear();
    kinds.clear();
    indices.clear();
    for (uint32_t i = 0; i < f.lights.size(); ++i) {
        FrameLight& fl = f.lights[i];
        if (!(fl.mask & layer_bit)) continue;
        if (fl.type != Light::Point && fl.type != Light::Spot) continue;
        if (fl.render_mode == Light::ForceVertex) continue;
        if (fl.cookie || (fl.type == Light::Spot && f.spot_cookie_custom)) continue;
        if (blocks.size() >= 32) return false;
        blocks.push_back(&add_block(f, fl));
        kinds.push_back(fl.type == Light::Spot ? AddKind::Spot : AddKind::Point);
        indices.push_back(i);
    }
    if (blocks.size() < ol.add_count || blocks.size() < 2) return false;
    // Verify every light in ol.add is present in the layer's shared pixel point/spot set.
    for (uint32_t k = 0; k < ol.add_count; ++k) {
        if (ol.add_kind[k] != AddKind::Point && ol.add_kind[k] != AddKind::Spot) return false;
        const LightBlock* want = ol.add[k];
        bool found = false;
        for (const LightBlock* b : blocks) {
            if (b == want) {
                found = true;
                break;
            }
        }
        if (!found) return false;
    }
    out = ol;
    out.add_count = uint32_t(blocks.size());
    out.add = blocks.data();
    out.add_kind = kinds.data();
    out.add_light_index = indices.data();
    return true;
}

bool layer_shared_grid_lights(const ObjectLights& ol, const Matrix4& cam_vp, const gfx::Viewport& vp,
                              float plane_z, int step, ObjectLights& out, uint64_t* out_sig_hash) {
    if (out_sig_hash) *out_sig_hash = 0;
    if (ol.vertex_lights || ol.has_demoted_local || ol.add_count < 2 || ol.add_count > 32) return false;
    if ((step != 16 && step != 24) || vp.width <= 0 || vp.height <= 0 || !cam_vp.m[0] || !cam_vp.m[5] ||
        !std::isfinite(plane_z))
        return false;
    const LightTarget* t = g_target;
    const Renderer* r = t ? t->renderer : nullptr;
    const int32_t layer = (r && !r->is_destroyed()) ? (r->game_object ? r->game_object->layer : 0) : (t ? t->layer : 0);
    const uint32_t layer_bit = 1u << (uint32_t(layer) & 31u);
    FrameLights& f = frame_lights();

    struct SharedGridCacheEntry {
        uint64_t content_epoch = 0;
        uint64_t stamp = 0;
        uint32_t layer_bit = 0;
        int step = 0;
        float plane_z = 0.0f;
        Matrix4 cam_vp{};
        gfx::Viewport vp{};
        bool overflow = false;
        uint32_t count = 0;
        uint64_t index_mask = 0;
        uint64_t sig_hash = 0;
        const LightBlock* blocks[32]{};
        AddKind kinds[32]{};
        uint32_t indices[32]{};
    };
    constexpr size_t kSharedCache = 8;
    static SharedGridCacheEntry cache[kSharedCache];
    static uint64_t cache_clock = 0;

    SharedGridCacheEntry* hit = nullptr;
    size_t victim = 0;
    uint64_t oldest = UINT64_MAX;
    for (size_t i = 0; i < kSharedCache; ++i) {
        auto& e = cache[i];
        if (e.content_epoch == f.content_epoch && e.layer_bit == layer_bit && e.step == step &&
            std::memcmp(&e.plane_z, &plane_z, sizeof(float)) == 0 && e.vp.x == vp.x && e.vp.y == vp.y &&
            e.vp.width == vp.width && e.vp.height == vp.height &&
            std::memcmp(e.cam_vp.m, cam_vp.m, sizeof(cam_vp.m)) == 0) {
            e.stamp = ++cache_clock;
            hit = &e;
            break;
        }
        if (e.content_epoch != f.content_epoch) {
            victim = i;
            oldest = 0;
        } else if (e.stamp < oldest) {
            oldest = e.stamp;
            victim = i;
        }
    }

    if (!hit) {
        // Compute world-space XY bounds of the full lattice-aligned viewport grid (matching SpriteLightGrid::compute).
        const int gx0 = vp.x / step * step;
        const int gy0 = vp.y / step * step;
        const int gw = (vp.width + vp.x - gx0 + step - 1) / step + 1;
        const int gh = (vp.height + vp.y - gy0 + step - 1) / step + 1;
        const int gx1 = gx0 + (gw - 1) * step;
        const int gy1 = gy0 + (gh - 1) * step;
        const float wx_a = ((gx0 - vp.x) * 2.0f / vp.width - 1.0f - cam_vp.m[12]) / cam_vp.m[0];
        const float wx_b = ((gx1 - vp.x) * 2.0f / vp.width - 1.0f - cam_vp.m[12]) / cam_vp.m[0];
        const float wy_a = (1.0f - (gy0 - vp.y) * 2.0f / vp.height - cam_vp.m[13]) / cam_vp.m[5];
        const float wy_b = (1.0f - (gy1 - vp.y) * 2.0f / vp.height - cam_vp.m[13]) / cam_vp.m[5];
        if (!std::isfinite(wx_a) || !std::isfinite(wx_b) || !std::isfinite(wy_a) || !std::isfinite(wy_b)) return false;
        const float x_lo = std::min(wx_a, wx_b);
        const float x_hi = std::max(wx_a, wx_b);
        const float y_lo = std::min(wy_a, wy_b);
        const float y_hi = std::max(wy_a, wy_b);
        const float pad_x = (x_hi - x_lo) * 1e-3f + 1e-3f;
        const float pad_y = (y_hi - y_lo) * 1e-3f + 1e-3f;
        const float vx0 = x_lo - pad_x, vx1 = x_hi + pad_x;
        const float vy0 = y_lo - pad_y, vy1 = y_hi + pad_y;

        auto& e = cache[victim];
        e.content_epoch = f.content_epoch;
        e.stamp = ++cache_clock;
        e.layer_bit = layer_bit;
        e.step = step;
        e.plane_z = plane_z;
        e.cam_vp = cam_vp;
        e.vp = vp;
        e.overflow = false;
        e.count = 0;
        e.index_mask = 0;
        uint64_t h = 0xcbf29ce484222325ull;
        for (uint32_t i = 0; i < f.lights.size(); ++i) {
            FrameLight& fl = f.lights[i];
            if (!(fl.mask & layer_bit)) continue;
            if (fl.type != Light::Point && fl.type != Light::Spot) continue;
            if (fl.render_mode == Light::ForceVertex) continue;
            if (fl.cookie || (fl.type == Light::Spot && f.spot_cookie_custom)) continue;
            // SpriteLightGrid::compute skips lights with !(z - light_pos.z > 0), and any light whose
            // world AABB misses [vx0, vx1] x [vy0, vy1] at plane_z contributes identically zero.
            if (!(plane_z > fl.pos.z)) continue;
            if (plane_z < fl.aabb_min.z || plane_z > fl.aabb_max.z) continue;
            if (fl.aabb_max.x < vx0 || fl.aabb_min.x > vx1 || fl.aabb_max.y < vy0 || fl.aabb_min.y > vy1) continue;
            if (e.count >= 32) {
                e.overflow = true;
                break;
            }
            const LightBlock& lb = add_block(f, fl);
            const AddKind kind = fl.type == Light::Spot ? AddKind::Spot : AddKind::Point;
            e.blocks[e.count] = &lb;
            e.kinds[e.count] = kind;
            e.indices[e.count] = i;
            if (i < 64) e.index_mask |= (1ull << i);
            const uint8_t kbyte = uint8_t(kind);
            h = hash_bytes64(h, &kbyte, sizeof(kbyte));
            h = hash_bytes64(h, lb.light_pos, sizeof(lb.light_pos));
            h = hash_bytes64(h, lb.light_color, sizeof(lb.light_color));
            h = hash_bytes64(h, lb.world_to_light, sizeof(lb.world_to_light));
            ++e.count;
        }
        e.sig_hash = h ? h : 1ull;
        hit = &e;
    }

    if (hit->overflow || hit->count < 2) return false;
    // Verify every light in ol.add that can contribute on plane_z is present in the viewport-culled shared set.
    for (uint32_t k = 0; k < ol.add_count; ++k) {
        if (ol.add_kind[k] != AddKind::Point && ol.add_kind[k] != AddKind::Spot) return false;
        const LightBlock* want = ol.add[k];
        if (!want) return false;
        if (!(plane_z > want->light_pos[2])) continue;
        bool found = false;
        if (ol.add_light_index) {
            const uint32_t li = ol.add_light_index[k];
            if (li < 64 && (hit->index_mask & (1ull << li)) && li < f.lights.size() && &f.lights[li].add == want) {
                found = true;
            }
        }
        if (!found) {
            for (uint32_t j = 0; j < hit->count; ++j) {
                if (hit->blocks[j] == want) {
                    found = true;
                    break;
                }
            }
        }
        if (!found) return false;
    }
    if (out_sig_hash) *out_sig_hash = hit->sig_hash;
    out = ol;
    out.add_count = hit->count;
    out.add = hit->blocks;
    out.add_kind = hit->kinds;
    out.add_light_index = hit->indices;
    return true;
}

// --- loading -------------------------------------------------------------------------------------------------------

namespace {

#define FLD(T, path, kind, m) RADICAL_SER_FIELD_OPT(T, path, kind, m)
#define PPTR(T, path, m) RADICAL_SER_STRUCT_OPT(T, path, m, &u::PPtr::kFields)
#define COLOR(T, path, m) RADICAL_SER_STRUCT_OPT(T, path, m, &u::Color::kFields)
#define TABLE(T, name, fields) const ser::FieldTable T = {name, fields, sizeof(fields) / sizeof(fields[0])}

struct LightData {
    u::PPtr game_object;
    LightBakingOutput baking;
    bool enabled = true;
    int32_t type = Light::Point;
    u::Color color{1, 1, 1, 1};
    float intensity = 1.0f, range = 10.0f, spot_angle = 30.0f, inner_spot_angle = 21.80208f;
    float cookie_size = 10.0f;
    u::Vector2 cookie_size_2d{0.0f, 0.0f};
    int32_t shadow_type = 0, shadow_resolution = -1, shadow_custom_resolution = -1;
    float shadow_strength = 1.0f, shadow_bias = 0.05f, shadow_normal_bias = 0.4f, shadow_near_plane = 0.2f;
    u::PPtr cookie;
    int32_t render_mode = Light::Auto;
    uint32_t culling_mask = 0xffffffffu;
    uint32_t rendering_layer_mask = 1;
    float bounce_intensity = 1.0f, color_temperature = 6570.0f;
    bool use_color_temperature = false;
};
const ser::Field kLightFields[] = {
    PPTR(LightData, "m_GameObject", game_object),
    FLD(LightData, "m_Enabled", Bool, enabled),
    FLD(LightData, "m_Type", I32, type),
    COLOR(LightData, "m_Color", color),
    FLD(LightData, "m_Intensity", F32, intensity),
    FLD(LightData, "m_Range", F32, range),
    FLD(LightData, "m_SpotAngle", F32, spot_angle),
    FLD(LightData, "m_InnerSpotAngle", F32, inner_spot_angle),
    FLD(LightData, "m_CookieSize", F32, cookie_size),
    RADICAL_SER_STRUCT_OPT(LightData, "m_CookieSize2D", cookie_size_2d, &u::Vector2::kFields),
    FLD(LightData, "m_Shadows.m_Type", I32, shadow_type),
    FLD(LightData, "m_Shadows.m_Resolution", I32, shadow_resolution),
    FLD(LightData, "m_Shadows.m_CustomResolution", I32, shadow_custom_resolution),
    FLD(LightData, "m_Shadows.m_Strength", F32, shadow_strength),
    FLD(LightData, "m_Shadows.m_Bias", F32, shadow_bias),
    FLD(LightData, "m_Shadows.m_NormalBias", F32, shadow_normal_bias),
    FLD(LightData, "m_Shadows.m_NearPlane", F32, shadow_near_plane),
    PPTR(LightData, "m_Cookie", cookie),
    FLD(LightData, "m_RenderMode", I32, render_mode),
    FLD(LightData, "m_CullingMask.m_Bits", U32, culling_mask),
    FLD(LightData, "m_RenderingLayerMask", U32, rendering_layer_mask),
    FLD(LightData, "m_BounceIntensity", F32, bounce_intensity),
    FLD(LightData, "m_ColorTemperature", F32, color_temperature),
    FLD(LightData, "m_UseColorTemperature", Bool, use_color_temperature),
    FLD(LightData, "m_BakingOutput.probeOcclusionLightIndex", I32, baking.probe_index),
    FLD(LightData, "m_BakingOutput.occlusionMaskChannel", I32, baking.mask_channel),
    FLD(LightData, "m_BakingOutput.lightmapBakeMode.lightmapBakeType", I32, baking.bake_type),
    FLD(LightData, "m_BakingOutput.lightmapBakeMode.mixedLightingMode", I32, baking.mixed_mode),
    FLD(LightData, "m_BakingOutput.isBaked", Bool, baking.is_baked),
};
TABLE(kLightTable, "Light", kLightFields);

Object* load_light(ser::ObjectHandle h) {
    LightData d;
    if (!assets::db().load_into(h, kLightTable, &d)) return nullptr;
    auto* l = new Light();
    l->managed_class = assets::engine_class(int32_t(ClassID::Light));
    l->enabled = d.enabled;
    l->baking = d.baking;
    l->type = d.type;
    l->color = {d.color.r, d.color.g, d.color.b, d.color.a};
    l->intensity = d.intensity;
    l->range = d.range;
    l->spot_angle = d.spot_angle;
    l->inner_spot_angle = d.inner_spot_angle;
    if (d.cookie_size_2d.x > 0.0f || d.cookie_size_2d.y > 0.0f) {
        l->cookie_size = d.cookie_size_2d.x > 0.0f ? d.cookie_size_2d.x : d.cookie_size;
        l->cookie_size_y = d.cookie_size_2d.y > 0.0f ? d.cookie_size_2d.y : 0.0f;
    } else {
        l->cookie_size = d.cookie_size;
        l->cookie_size_y = 0.0f;
    }
    l->shadows = d.shadow_type;
    l->shadow_resolution = d.shadow_resolution;
    l->shadow_custom_resolution = d.shadow_custom_resolution;
    l->shadow_strength = d.shadow_strength;
    l->shadow_bias = d.shadow_bias;
    l->shadow_normal_bias = d.shadow_normal_bias;
    l->shadow_near_plane = d.shadow_near_plane;
    l->render_mode = d.render_mode;
    l->culling_mask = d.culling_mask;
    l->rendering_layer_mask = d.rendering_layer_mask;
    l->bounce_intensity = d.bounce_intensity;
    l->color_temperature = d.color_temperature;
    l->use_color_temperature = d.use_color_temperature;
    assets::adopt(h, l);
    if (!d.cookie.null())
        if (Object* c = assets::load(h.file, d.cookie)) l->cookie_id = c->instance_id;
    assets::attach_game_object(h, d.game_object);
    return l;
}

struct RenderSettingsData {
    bool fog = false;
    u::Color fog_color{0.5f, 0.5f, 0.5f, 1};
    int32_t fog_mode = 3;
    float fog_density = 0.01f, fog_start = 0.0f, fog_end = 300.0f;
    u::Color sky{0.212f, 0.227f, 0.259f, 1}, equator{0.114f, 0.125f, 0.133f, 1}, ground{0.047f, 0.043f, 0.035f, 1};
    float ambient_intensity = 1.0f;
    int32_t ambient_mode = 0;
    float probe[27] = {};
    u::PPtr skybox, spot_cookie;
};

#define PROBE(i, name) FLD(RenderSettingsData, "m_AmbientProbe." name, F32, probe[i])
const ser::Field kRenderSettingsFields[] = {
    FLD(RenderSettingsData, "m_Fog", Bool, fog),
    COLOR(RenderSettingsData, "m_FogColor", fog_color),
    FLD(RenderSettingsData, "m_FogMode", I32, fog_mode),
    FLD(RenderSettingsData, "m_FogDensity", F32, fog_density),
    FLD(RenderSettingsData, "m_LinearFogStart", F32, fog_start),
    FLD(RenderSettingsData, "m_LinearFogEnd", F32, fog_end),
    COLOR(RenderSettingsData, "m_AmbientSkyColor", sky),
    COLOR(RenderSettingsData, "m_AmbientEquatorColor", equator),
    COLOR(RenderSettingsData, "m_AmbientGroundColor", ground),
    FLD(RenderSettingsData, "m_AmbientIntensity", F32, ambient_intensity),
    FLD(RenderSettingsData, "m_AmbientMode", I32, ambient_mode),
    PPTR(RenderSettingsData, "m_SkyboxMaterial", skybox),
    PPTR(RenderSettingsData, "m_SpotCookie", spot_cookie),
    PROBE(0, "sh[ 0]"), PROBE(1, "sh[ 1]"), PROBE(2, "sh[ 2]"), PROBE(3, "sh[ 3]"), PROBE(4, "sh[ 4]"),
    PROBE(5, "sh[ 5]"), PROBE(6, "sh[ 6]"), PROBE(7, "sh[ 7]"), PROBE(8, "sh[ 8]"), PROBE(9, "sh[ 9]"),
    PROBE(10, "sh[10]"), PROBE(11, "sh[11]"), PROBE(12, "sh[12]"), PROBE(13, "sh[13]"), PROBE(14, "sh[14]"),
    PROBE(15, "sh[15]"), PROBE(16, "sh[16]"), PROBE(17, "sh[17]"), PROBE(18, "sh[18]"), PROBE(19, "sh[19]"),
    PROBE(20, "sh[20]"), PROBE(21, "sh[21]"), PROBE(22, "sh[22]"), PROBE(23, "sh[23]"), PROBE(24, "sh[24]"),
    PROBE(25, "sh[25]"), PROBE(26, "sh[26]"),
};
#undef PROBE
TABLE(kRenderSettingsTable, "RenderSettings", kRenderSettingsFields);

Object* load_render_settings(ser::ObjectHandle h) {
    RenderSettingsData d;
    if (!assets::db().load_into(h, kRenderSettingsTable, &d)) return nullptr;
    auto* rs = new RenderSettings();
    rs->managed_class = assets::engine_class(int32_t(ClassID::RenderSettings));
    rs->file = h.file->name();
    rs->fog = d.fog;
    rs->fog_color = {d.fog_color.r, d.fog_color.g, d.fog_color.b, d.fog_color.a};
    rs->fog_mode = d.fog_mode;
    rs->fog_density = d.fog_density;
    rs->fog_start = d.fog_start;
    rs->fog_end = d.fog_end;
    rs->ambient_sky = {d.sky.r, d.sky.g, d.sky.b, d.sky.a};
    rs->ambient_equator = {d.equator.r, d.equator.g, d.equator.b, d.equator.a};
    rs->ambient_ground = {d.ground.r, d.ground.g, d.ground.b, d.ground.a};
    rs->ambient_intensity = d.ambient_intensity;
    rs->ambient_mode = d.ambient_mode;
    std::memcpy(rs->ambient_probe, d.probe, sizeof d.probe);
    assets::adopt(h, rs);
    if (!d.skybox.null())
        if (auto* m = fast_object_cast<Material>(assets::load(h.file, d.skybox))) rs->skybox_id = m->instance_id;
    if (!d.spot_cookie.null()) {
        const ser::ObjectHandle sh = assets::db().resolve(h.file, d.spot_cookie);
        if (Object* c = assets::load(h.file, d.spot_cookie)) {
            rs->spot_cookie_id = c->instance_id;
            const std::string& fn = (sh && sh.file) ? sh.file->name() : std::string();
            if (c->name == "Soft" && (strcasecmp(fn.c_str(), "Resources/unity default resources") == 0 ||
                                      strcasecmp(fn.c_str(), "Resources/unity_builtin_extra") == 0)) {
                rs->default_spot_cookie_id = c->instance_id;
            }
        }
    }
    g_lights_generation++;
    RLOG("light", "%s: RenderSettings ambient mode %d, sky (%.3f, %.3f, %.3f)", rs->file.c_str(), rs->ambient_mode,
         double(rs->ambient_sky.r), double(rs->ambient_sky.g), double(rs->ambient_sky.b));
    return rs;
}

Component* make_light() {
    auto* l = new Light();
    l->managed_class = assets::engine_class(int32_t(ClassID::Light));
    return l;
}

const bool g_registered = [] {
    assets::register_factory(ClassID::Light, load_light);
    assets::register_factory(ClassID::RenderSettings, load_render_settings);
    player::register_component_maker("UnityEngine.Light", make_light, clone_light);
    return true;
}();

}  // namespace

Component* clone_light(const Component* src_c) {
    auto* src = static_cast<const Light*>(src_c);
    auto* l = new Light();
    l->managed_class = assets::engine_class(int32_t(ClassID::Light));
    l->enabled = src->enabled;
    l->baking = src->baking;
    l->type = src->type;
    l->color = src->color;
    l->intensity = src->intensity;
    l->range = src->range;
    l->spot_angle = src->spot_angle;
    l->inner_spot_angle = src->inner_spot_angle;
    l->cookie_size = src->cookie_size;
    l->cookie_size_y = src->cookie_size_y;
    l->bounce_intensity = src->bounce_intensity;
    l->color_temperature = src->color_temperature;
    l->use_color_temperature = src->use_color_temperature;
    l->render_mode = src->render_mode;
    l->culling_mask = src->culling_mask;
    l->rendering_layer_mask = src->rendering_layer_mask;
    l->shadows = src->shadows;
    l->shadow_resolution = src->shadow_resolution;
    l->shadow_custom_resolution = src->shadow_custom_resolution;
    l->shadow_strength = src->shadow_strength;
    l->shadow_bias = src->shadow_bias;
    l->shadow_normal_bias = src->shadow_normal_bias;
    l->shadow_near_plane = src->shadow_near_plane;
    l->cookie_id = src->cookie_id;
    return l;
}

void note_light_changed() {
    g_active_lights_need_resync.store(true, std::memory_order_release);
    g_lights_generation++;
}

void note_light_changed(Light* l) {
    if (l) g_active_lights.sync(l);
    g_lights_generation++;
}

void light_enabled_changed(Behaviour* b) {
    if (!b || b->class_id != ClassID::Light) return;
    g_active_lights.sync(static_cast<Light*>(b));
    g_lights_generation++;
}

}  // namespace radical::render
