// Drawing a ParticleSystemRenderer: one quad per particle, built on the CPU in world space and sent as one transient
// draw (render/renderer.h), the path SpriteRenderer uses. Billboard (view, world, local and facing alignment),
// stretched, horizontal and vertical billboards; sort modes; texture sheet animation (grid and sprites); size, colour
// and rotation over lifetime and by speed; renderer flip, pivot and min/max particle size.
#include <algorithm>
#include <cmath>

#include "core/log.h"
#include "particles/internal.h"
#include "player/player.h"
#include "render/material.h"
#include "render/objects.h"
#include "render/renderer.h"

namespace radical::particles {

namespace {

int32_t prop_main_tex() {
    static int32_t id = render::property_id("_MainTex");
    return id;
}
int32_t prop_renderer_color() {
    static int32_t id = render::property_id("_RendererColor");
    return id;
}
int32_t prop_flip() {
    static int32_t id = render::property_id("_Flip");
    return id;
}

// Salts of the draw-time randoms (particles/math.h rand01): fixed per particle.
enum : uint32_t { kSaltRow = 101, kSaltStartFrame, kSaltFrameCurve, kSaltFlipX, kSaltFlipY, kSaltColorLife,
                  kSaltColorSpeed, kSaltSizeX, kSaltSizeY, kSaltSizeSpeedX, kSaltSizeSpeedY };

// Reused across draws (submit_transient_draw copies them out synchronously): no allocation once warm.
std::vector<uint16_t> g_indices;
std::vector<uint32_t> g_order;
std::vector<std::pair<float, uint32_t>> g_keys;  // (sort key, particle index): sorted in place, no temporary buffer
std::vector<Vector3> g_pos;
std::vector<Color> g_col;
std::vector<Vector2> g_uv;

Color unpack(uint32_t c) {
    return {float(c & 255) / 255.0f, float((c >> 8) & 255) / 255.0f, float((c >> 16) & 255) / 255.0f,
            float(c >> 24) / 255.0f};
}

float speed_fraction(float speed, Vector2 range) {
    const float span = range.y - range.x;
    return span > 0 ? std::clamp((speed - range.x) / span, 0.0f, 1.0f) : 0.0f;
}

const render::Sprite* live_sprite(int32_t id) {
    if (!id) return nullptr;
    auto* sp = dynamic_cast<const render::Sprite*>(find_object(id));
    return sp && !sp->is_destroyed() ? sp : nullptr;
}

struct CameraBasis {
    Vector3 pos{0, 0, 0}, right{1, 0, 0}, up{0, 1, 0}, forward{0, 0, 1};
    bool ortho = true;
    float ortho_size = 5, tan_half_fov = 0.577f;
};

CameraBasis camera_basis(const Camera* cam) {
    CameraBasis b;
    if (!cam) return b;
    b.ortho = cam->orthographic;
    b.ortho_size = cam->orthographic_size;
    b.tan_half_fov = std::tan(cam->field_of_view * 0.5f * 3.14159265f / 180.0f);
    if (const Transform* t = cam->game_object ? cam->game_object->transform() : nullptr) {
        const Quaternion q = t->rotation();
        b.pos = t->position();
        b.right = rotate(q, Vector3{1, 0, 0});
        b.up = rotate(q, Vector3{0, 1, 0});
        b.forward = rotate(q, Vector3{0, 0, 1});
    }
    return b;
}

}  // namespace

int32_t sheet_frame(const TextureSheetModule& ts, const Particle& p, float t, float speed, int32_t frames) {
    if (frames <= 1) return 0;
    const uint32_t s = p.seed;
    float fr = 0;
    switch (ts.time_mode) {
        case 1: fr = ts.frame_over_time.eval(speed_fraction(speed, ts.speed_range), rand01(s, kSaltFrameCurve)); break;
        case 2: fr = std::fmod((p.start_lifetime - p.lifetime) * ts.fps / float(frames), 1.0f); break;
        default: {
            float tt = t * std::max(ts.cycles, 0.0f);
            tt -= std::floor(tt);
            if (t >= 1 && ts.cycles > 0) tt = 1;
            fr = ts.frame_over_time.eval(tt, rand01(s, kSaltFrameCurve));
            break;
        }
    }
    int32_t frame = int32_t(std::floor(fr * float(frames)));
    // Start frame is serialized as a fraction of the sheet, as frame over time is.
    frame += int32_t(std::floor(ts.start_frame.eval(0, rand01(s, kSaltStartFrame)) * float(frames)));
    return ((frame % frames) + frames) % frames;
}

void ParticleSystem::unlink_cached_renderer() {
    if (ParticleSystemRenderer* r = cached_renderer) {
        cached_renderer = nullptr;
        if (r->cached_system == this) r->cached_system = nullptr;
    }
}

void ParticleSystemRenderer::unlink_cached_system() {
    if (ParticleSystem* ps = cached_system) {
        cached_system = nullptr;
        if (ps->cached_renderer == this) ps->cached_renderer = nullptr;
    }
}

ParticleSystemRenderer::~ParticleSystemRenderer() {
    begin_destroy();
    unlink_cached_system();
}

void ParticleSystemRenderer::on_retire() {
    unlink_cached_system();
    render::Renderer::on_retire();
}

ParticleSystem* system_of(const ParticleSystemRenderer* r) {
    if (!r || r->is_destroyed() || !r->game_object) return nullptr;
    if (ParticleSystem* cached = r->cached_system) {
        if (!cached->is_destroyed() && cached->game_object == r->game_object) return cached;
        const_cast<ParticleSystemRenderer*>(r)->unlink_cached_system();
    }
    for (Component* c : r->game_object->components) {
        if (c && !c->is_destroyed() && c->class_id == ClassID::ParticleSystem) {
            auto* ps = static_cast<ParticleSystem*>(c);
            ps->unlink_cached_renderer();
            r->cached_system = ps;
            ps->cached_renderer = const_cast<ParticleSystemRenderer*>(r);
            return ps;
        }
    }
    return nullptr;
}

ParticleSystemRenderer* renderer_of(const ParticleSystem* ps) {
    if (!ps || ps->is_destroyed() || !ps->game_object) return nullptr;
    if (ParticleSystemRenderer* cached = ps->cached_renderer) {
        if (!cached->is_destroyed() && cached->game_object == ps->game_object) return cached;
        const_cast<ParticleSystem*>(ps)->unlink_cached_renderer();
    }
    for (Component* c : ps->game_object->components) {
        if (c && !c->is_destroyed() && c->class_id == ClassID::ParticleSystemRenderer) {
            auto* r = static_cast<ParticleSystemRenderer*>(c);
            r->unlink_cached_system();
            ps->cached_renderer = r;
            r->cached_system = const_cast<ParticleSystem*>(ps);
            return r;
        }
    }
    return nullptr;
}

bool renderer_visible(const ParticleSystemRenderer* r) {
    if (!r || r->is_destroyed() || !r->enabled || r->force_rendering_off || r->render_mode == 5) return false;
    if (!r->game_object || r->game_object->is_destroyed() || r->persistent_asset) return false;
    if (!player::active_in_hierarchy(r->game_object)) return false;
    const ParticleSystem* ps = system_of(r);
    if (!ps || ps->particles.empty()) return false;
    return r->active_material(0) != nullptr;
}

Vector3 renderer_sort_position(const ParticleSystemRenderer* r) {
    const Transform* t = r && r->game_object ? r->game_object->transform() : nullptr;
    return t ? t->position() : Vector3{0, 0, 0};
}

bool renderer_world_bounds(const ParticleSystemRenderer* r, Vector3& center, Vector3& extents, int64_t cache_stamp) {
    if (!r || r->render_mode == 4 || r->render_mode == 5 || r->min_particle_size > 0.0f) return false;
    const ParticleSystem* ps = system_of(r);
    if (!ps || ps->particles.empty()) return false;
    if (cache_stamp >= 0 && r->bounds_cache_stamp == cache_stamp && r->bounds_cache_count == ps->particles.size()) {
        if (!r->bounds_cache_valid) return false;
        center = r->bounds_cache_center;
        extents = r->bounds_cache_extents;
        return true;
    }
    auto store = [&](bool ok) {
        if (cache_stamp >= 0) {
            r->bounds_cache_stamp = cache_stamp;
            r->bounds_cache_count = ps->particles.size();
            r->bounds_cache_valid = ok;
            if (ok) {
                r->bounds_cache_center = center;
                r->bounds_cache_extents = extents;
            }
        }
        return ok;
    };
    Frame f;
    if (!make_frame(ps, f)) return store(false);
    const SystemConfig& c = ps->cfg();
    const SizeModule& size_mod = c.size.get();
    const SizeBySpeedModule& size_speed = c.size_by_speed.get();
    const float scx = std::fabs(f.scale.x), scy = std::fabs(f.scale.y);
    const bool stretched = r->render_mode == 1;

    // Worst-case quad reach per unit (sx, sy) across the renderer pivot and any Sprites-mode texture sheet.
    // build_quads() places corners at wp + rr * sx * (r->pivot.x - (px - 0.5) +- 0.5) + uu * sy * (...).
    float reach_x = 0.5f + std::fabs(r->pivot.x);
    float reach_y = 0.5f + std::fabs(r->pivot.y);
    float max_ax = 1.0f, max_ay = 1.0f;
    const TextureSheetModule& ts = c.texture_sheet.get();
    if (ts.enabled && ts.mode == 1 && !ts.sprite_ids.empty()) {
        float ax_hi = 0.0f, ay_hi = 0.0f;
        bool any_missing = false;
        for (int32_t sid : ts.sprite_ids) {
            if (const render::Sprite* sp = live_sprite(sid)) {
                float ax = 1.0f, ay = 1.0f;
                const float w = sp->rect.width, h = sp->rect.height;
                if (w > 0.0f && h > 0.0f) {
                    if (w >= h) ay = h / w;
                    else ax = w / h;
                }
                ax_hi = std::max(ax_hi, ax);
                ay_hi = std::max(ay_hi, ay);
                reach_x = std::max(reach_x, 0.5f + std::fabs(r->pivot.x - (sp->pivot_norm.x - 0.5f)));
                reach_y = std::max(reach_y, 0.5f + std::fabs(r->pivot.y - (sp->pivot_norm.y - 0.5f)));
            } else {
                any_missing = true;
            }
        }
        max_ax = any_missing ? 1.0f : (ax_hi > 0.0f ? ax_hi : 1.0f);
        max_ay = any_missing ? 1.0f : (ay_hi > 0.0f ? ay_hi : 1.0f);
    }

    Vector3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    bool any = false;
    for (const Particle& p : ps->particles) {
        const float t = p.start_lifetime > 0.0f ? std::clamp(1.0f - p.lifetime / p.start_lifetime, 0.0f, 1.0f) : 0.0f;
        float sx = p.start_size.x;
        float sy = c.main.size3d ? p.start_size.y : p.start_size.x;
        float speed = 0.0f;
        if (size_speed.enabled || stretched)
            speed = length(f.vector_to_world(p.velocity + p.animated_velocity));
        if (size_mod.enabled) {
            const float mx = size_mod.x.eval(t, rand01(p.seed, kSaltSizeX));
            sx *= mx;
            sy *= size_mod.separate_axes ? size_mod.y.eval(t, rand01(p.seed, kSaltSizeY)) : mx;
        }
        if (size_speed.enabled) {
            const float fr = speed_fraction(speed, size_speed.range);
            const float mx = size_speed.x.eval(fr, rand01(p.seed, kSaltSizeSpeedX));
            sx *= mx;
            sy *= size_speed.separate_axes ? size_speed.y.eval(fr, rand01(p.seed, kSaltSizeSpeedY)) : mx;
        }
        sx = std::fabs(sx) * scx * max_ax;
        sy = std::fabs(sy) * scy * max_ay;
        float hx, hy;
        if (stretched) {
            // Stretched billboard is centred on wp with half-axes (len/2, sy/2).
            hx = 0.5f * (sx * std::fabs(r->length_scale) + speed * std::fabs(r->velocity_scale));
            hy = 0.5f * sy;
        } else {
            hx = sx * reach_x;
            hy = sy * reach_y;
        }
        // Conservative Euclidean radius covering any rotation and camera orientation.
        const float rad = std::sqrt(hx * hx + hy * hy) * 1.001f;
        const Vector3 wp = f.to_world(p.position);
        lo = {std::min(lo.x, wp.x - rad), std::min(lo.y, wp.y - rad), std::min(lo.z, wp.z - rad)};
        hi = {std::max(hi.x, wp.x + rad), std::max(hi.y, wp.y + rad), std::max(hi.z, wp.z + rad)};
        any = true;
    }
    if (!any) return store(false);
    center = (lo + hi) * 0.5f;
    extents = (hi - lo) * 0.5f;
    return store(true);
}

void ParticleSystemRenderer::compute_local_bounds(Vector3& center, Vector3& extents) const {
    center = {0, 0, 0};
    extents = {0, 0, 0};
    const ParticleSystem* ps = system_of(this);
    if (!ps || ps->particles.empty()) return;
    Frame f;
    if (!make_frame(ps, f)) return;
    const Transform* t = game_object->transform();
    Vector3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    for (const Particle& p : ps->particles) {
        const Vector3 lp = t->inverse_transform_point(f.to_world(p.position));
        const float s = std::max(p.start_size.x, p.start_size.y) * 0.5f;
        lo = {std::min(lo.x, lp.x - s), std::min(lo.y, lp.y - s), std::min(lo.z, lp.z - s)};
        hi = {std::max(hi.x, lp.x + s), std::max(hi.y, lp.y + s), std::max(hi.z, lp.z + s)};
    }
    center = (lo + hi) * 0.5f;
    extents = (hi - lo) * 0.5f;
}

namespace {

// One quad per particle (4 vertices: corners, colours, UVs) in world space into g_pos, g_col and g_uv, facing `cam`.
// Returns the first sprite of a Sprites-mode texture sheet (its texture draws), or null.
const render::Sprite* build_quads(const ParticleSystemRenderer* r, const ParticleSystem* ps, const Frame& f,
                                  const CameraBasis& cam) {
    const SystemConfig& c = ps->cfg();
    const size_t n = std::min<size_t>(ps->particles.size(), 16383);  // 16-bit indices: 4 vertices each
    // Draw order (sort mode).
    g_order.resize(n);
    for (size_t i = 0; i < n; i++) g_order[i] = uint32_t(i);
    if (r->sort_mode != 0 && n > 1) {
        g_keys.resize(n);
        for (size_t i = 0; i < n; i++) {
            const Particle& p = ps->particles[i];
            float key;
            switch (r->sort_mode) {
                case 1: key = -length(f.to_world(p.position) - cam.pos); break;            // far first
                case 2: key = p.start_lifetime - p.lifetime; break;                        // oldest last
                case 3: key = p.lifetime - p.start_lifetime; break;                        // youngest last
                default: key = -dot(f.to_world(p.position) - cam.pos, cam.forward); break; // depth: far first
            }
            g_keys[i] = {key, uint32_t(i)};
        }
        // The index breaks ties, so std::sort is stable here without std::stable_sort's buffer.
        std::sort(g_keys.begin(), g_keys.end());
        for (size_t i = 0; i < n; i++) g_order[i] = g_keys[i].second;
    }

    // Texture sheet.
    const TextureSheetModule& ts = c.texture_sheet.get();
    const bool sheet = ts.enabled && (ts.mode == 1 ? !ts.sprite_ids.empty() : (ts.tiles_x > 1 || ts.tiles_y > 1));
    const int32_t tiles_x = std::max(1, ts.tiles_x), tiles_y = std::max(1, ts.tiles_y);
    const int32_t frames = !sheet ? 1
                           : ts.mode == 1 ? int32_t(ts.sprite_ids.size())
                           : ts.animation_type == 1 ? tiles_x
                                                    : tiles_x * tiles_y;
    const render::Sprite* first_sprite = ts.enabled && ts.mode == 1 && !ts.sprite_ids.empty()
                                             ? live_sprite(ts.sprite_ids[0])
                                             : nullptr;

    // Size limits from the camera: min/max particle size are fractions of the viewport's height.
    auto viewport_height_at = [&](Vector3 wp) {
        if (cam.ortho) return 2 * cam.ortho_size;
        return 2 * std::max(0.0f, dot(wp - cam.pos, cam.forward)) * cam.tan_half_fov;
    };

    const ColorModule& col_mod = c.color.get();
    const ColorBySpeedModule& col_speed = c.color_by_speed.get();
    const SizeModule& size_mod = c.size.get();
    const SizeBySpeedModule& size_speed = c.size_by_speed.get();
    const Vector3 size_scale = f.scale;

    g_pos.clear();
    g_col.clear();
    g_uv.clear();
    for (size_t k = 0; k < n; k++) {
        const Particle& p = ps->particles[g_order[k]];
        const float t = std::clamp(1 - p.lifetime / p.start_lifetime, 0.0f, 1.0f);
        const uint32_t s = p.seed;
        const Vector3 wvel = f.vector_to_world(p.velocity + p.animated_velocity);
        const float speed = length(wvel);

        // Colour.
        Color color = unpack(p.start_color);
        if (col_mod.enabled) {
            const Color m = col_mod.gradient.eval(t, rand01(s, kSaltColorLife));
            color = {color.r * m.r, color.g * m.g, color.b * m.b, color.a * m.a};
        }
        if (col_speed.enabled) {
            const Color m = col_speed.gradient.eval(speed_fraction(speed, col_speed.range), rand01(s, kSaltColorSpeed));
            color = {color.r * m.r, color.g * m.g, color.b * m.b, color.a * m.a};
        }

        // Size.
        float sx = p.start_size.x, sy = c.main.size3d ? p.start_size.y : p.start_size.x;
        if (size_mod.enabled) {
            const float mx = size_mod.x.eval(t, rand01(s, kSaltSizeX));
            sx *= mx;
            sy *= size_mod.separate_axes ? size_mod.y.eval(t, rand01(s, kSaltSizeY)) : mx;
        }
        if (size_speed.enabled) {
            const float fr = speed_fraction(speed, size_speed.range);
            const float mx = size_speed.x.eval(fr, rand01(s, kSaltSizeSpeedX));
            sx *= mx;
            sy *= size_speed.separate_axes ? size_speed.y.eval(fr, rand01(s, kSaltSizeSpeedY)) : mx;
        }
        // The emitter's scale (Hierarchy or Local scaling) stretches the quad on each axis, 3D start size or not: a
        // system on a transform scaled (3.8, 1.7) draws its round sprite as a flat ellipse.
        sx *= std::fabs(size_scale.x);
        sy *= std::fabs(size_scale.y);
        if (!(sx > 0) && !(sy > 0)) continue;
        const Vector3 wp = f.to_world(p.position);
        if (r->max_particle_size > 0 || r->min_particle_size > 0) {
            const float vh = viewport_height_at(wp);
            if (vh > 0) {
                const float hi = r->max_particle_size * vh, lo = r->min_particle_size * vh;
                const float m = std::max(sx, sy);
                if (r->max_particle_size > 0 && m > hi && m > 0) {
                    sx *= hi / m;
                    sy *= hi / m;
                } else if (m < lo && m > 0) {
                    sx *= lo / m;
                    sy *= lo / m;
                }
            }
        }

        // UVs: the frame's rectangle.
        float u0 = 0, v0 = 0, u1 = 1, v1 = 1;
        float px = 0.5f, py = 0.5f;  // the quad's pivot (sprites)
        float aspect_x = 1, aspect_y = 1;
        if (sheet) {
            const int32_t frame = sheet_frame(ts, p, t, speed, frames);
            if (ts.mode == 1) {
                if (const render::Sprite* sp = live_sprite(ts.sprite_ids[size_t(frame)])) {
                    const Vector4 uv = sp->outer_uvs();
                    u0 = uv.x, v0 = uv.y, u1 = uv.z, v1 = uv.w;
                    const float w = sp->rect.width, h = sp->rect.height;
                    if (w > 0 && h > 0) {
                        if (w >= h) aspect_y = h / w;
                        else aspect_x = w / h;
                    }
                    px = sp->pivot_norm.x;
                    py = sp->pivot_norm.y;
                }
            } else {
                int32_t col, row;
                if (ts.animation_type == 1) {
                    col = frame;
                    row = ts.row_mode == 0 ? ts.row_index : int32_t(rand01(s, kSaltRow) * float(tiles_y));
                    row = std::clamp(row, 0, tiles_y - 1);
                } else {
                    col = frame % tiles_x;
                    row = frame / tiles_x;
                }
                u0 = float(col) / float(tiles_x);
                u1 = float(col + 1) / float(tiles_x);
                v1 = 1 - float(row) / float(tiles_y);
                v0 = 1 - float(row + 1) / float(tiles_y);
            }
            if (ts.flip_u > 0 && rand01(s, kSaltFlipX) < ts.flip_u) std::swap(u0, u1);
            if (ts.flip_v > 0 && rand01(s, kSaltFlipY) < ts.flip_v) std::swap(v0, v1);
        } else if (first_sprite) {
            const Vector4 uv = first_sprite->outer_uvs();
            u0 = uv.x, v0 = uv.y, u1 = uv.z, v1 = uv.w;
        }
        if (r->flip.x > 0 && rand01(s, kSaltFlipX + 50) < r->flip.x) std::swap(u0, u1);
        if (r->flip.y > 0 && rand01(s, kSaltFlipY + 50) < r->flip.y) std::swap(v0, v1);
        sx *= aspect_x;
        sy *= aspect_y;

        // The quad's axes.
        Vector3 ax, ay;
        Vector3 center = wp;
        if (r->render_mode == 1) {  // Stretched billboard: along the velocity on screen
            Vector3 v = wvel * r->velocity_scale;
            Vector3 dir = wvel - cam.forward * dot(wvel, cam.forward);
            float dl = length(dir);
            if (dl < 1e-6f) {
                dir = cam.up;
                dl = 1;
            }
            dir = dir * (1.0f / dl);
            const float len = sx * r->length_scale + length(v);
            Vector3 side = cross(cam.forward, dir);
            ax = dir * (len * 0.5f);  // u along the velocity, centred on the particle
            ay = side * (sy * 0.5f);
        } else {
            Vector3 right = cam.right, up = cam.up;
            switch (r->render_mode) {
                case 2: right = {1, 0, 0}; up = {0, 0, 1}; break;  // Horizontal billboard: lies in XZ
                case 3: {                                            // Vertical billboard: upright, faces the camera
                    Vector3 fwd = cam.forward;
                    fwd.y = 0;
                    const float fl = length(fwd);
                    fwd = fl > 1e-6f ? fwd * (1.0f / fl) : Vector3{0, 0, 1};
                    up = {0, 1, 0};
                    right = cross(up, fwd);
                    break;
                }
                default:
                    if (r->render_alignment == 1) {  // World
                        right = {1, 0, 0};
                        up = {0, 1, 0};
                    } else if (r->render_alignment == 2) {  // Local
                        right = f.emitter_rot * Vector3{1, 0, 0};
                        up = f.emitter_rot * Vector3{0, 1, 0};
                    } else if (r->render_alignment == 3 && !cam.ortho) {  // Facing the camera's position
                        const Vector3 to = normalized(wp - cam.pos);
                        right = normalized(cross(cam.up, to));
                        up = cross(to, right);
                    }
                    break;
            }
            // Rotation: positive turns clockwise as seen by the camera.
            const float a = -p.rotation;
            const float ca = std::cos(a), sa = std::sin(a);
            const Vector3 rr = right * ca + up * sa;
            const Vector3 uu = up * ca - right * sa;
            ax = rr * (sx * 0.5f);
            ay = uu * (sy * 0.5f);
            // Sprite pivot, then the renderer's pivot (in particle sizes).
            center = wp - rr * (sx * (px - 0.5f)) - uu * (sy * (py - 0.5f));
            center = center + rr * (sx * r->pivot.x) + uu * (sy * r->pivot.y);
        }
        const Vector3 corners[4] = {center - ax - ay, center - ax + ay, center + ax + ay, center + ax - ay};
        const Vector2 uvs[4] = {{u0, v0}, {u0, v1}, {u1, v1}, {u1, v0}};
        for (int i = 0; i < 4; i++) {
            g_pos.push_back(corners[i]);
            g_col.push_back(color);
            g_uv.push_back(uvs[i]);
        }
    }
    return first_sprite;
}

}  // namespace

void draw_renderer(const ParticleSystemRenderer* r) {
    if (!renderer_visible(r)) return;
    ParticleSystem* ps = system_of(r);
    render::Material* mat = r->active_material(0);
    if (!mat || !mat->shader || mat->shader->is_destroyed() || !mat->shader->data) return;
    if (r->render_mode == 4) {  // Mesh: not drawn
        RWARN_ONCE("particles", "ParticleSystemRenderer mesh render mode is not drawn ('%s')",
                   r->game_object->name.c_str());
        return;
    }
    Frame f;
    if (!make_frame(ps, f)) return;
    const CameraBasis cam = camera_basis(render::current_camera());
    const render::Sprite* first_sprite = build_quads(r, ps, f, cam);

    const size_t quads = g_pos.size() / 4;
    if (quads == 0) return;
    if (g_indices.size() < quads * 6) {
        const size_t have = g_indices.size() / 6;
        g_indices.resize(quads * 6);
        for (size_t q = have; q < quads; q++) {
            const uint16_t b = uint16_t(q * 4);
            uint16_t* ix = &g_indices[q * 6];
            ix[0] = b; ix[1] = uint16_t(b + 1); ix[2] = uint16_t(b + 2);
            ix[3] = b; ix[4] = uint16_t(b + 2); ix[5] = uint16_t(b + 3);
        }
    }
    const size_t nv = g_pos.size();

    static render::PropertySheet overrides;
    if (const render::PropertySheet* pb = r->property_block_if_any()) overrides = *pb;
    else overrides.clear();
    // Sprites mode draws its sprites' texture.
    if (!overrides.find(prop_main_tex()) && first_sprite && first_sprite->texture &&
        !first_sprite->texture->is_destroyed())
        overrides.set_texture(prop_main_tex(), first_sprite->texture);
    const float one[4] = {1, 1, 1, 1};
    if (!overrides.find(prop_renderer_color()) && !mat->props.find(prop_renderer_color()))
        overrides.set_vector(prop_renderer_color(), one);
    if (!overrides.find(prop_flip()) && !mat->props.find(prop_flip())) overrides.set_vector(prop_flip(), one);

    render::TransientStream streams[3];
    streams[0].attrib = {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0};
    streams[0].data = g_pos.data();
    streams[0].stride = sizeof(Vector3);
    streams[0].vertex_count = uint32_t(nv);
    streams[1].attrib = {gfx::Semantic::Color, 0, gfx::AttribFormat::Float32, 4, 1, 0};
    streams[1].data = g_col.data();
    streams[1].stride = sizeof(Color);
    streams[1].vertex_count = uint32_t(nv);
    streams[2].attrib = {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 2, 0};
    streams[2].data = g_uv.data();
    streams[2].stride = sizeof(Vector2);
    streams[2].vertex_count = uint32_t(nv);

    render::TransientDraw draw;
    draw.material = mat;
    draw.override_props = &overrides;
    draw.world = render::Matrix4::identity();  // vertices are in world space, as Unity's particle meshes are
    draw.streams = streams;
    draw.stream_count = 3;
    draw.indices = g_indices.data();
    draw.index_count = uint32_t(quads * 6);
    draw.index32 = false;
    draw.topology = gfx::Topology::Triangles;
    draw.camera_pass_only = true;
    render::submit_transient_draw(draw);
}

bool bake_mesh(const ParticleSystemRenderer* r, const Camera* camera, int32_t options, render::Mesh* out) {
    if (!out) return false;
    out->clear(false);
    // Unlike drawing, baking ignores whether the renderer is enabled (UI particle components turn the renderers off
    // and bake them themselves).
    if (!r || r->is_destroyed() || r->render_mode == 4 || r->render_mode == 5) return true;
    ParticleSystem* ps = system_of(r);
    if (!ps || ps->particles.empty()) return true;
    const Transform* t = r->game_object ? r->game_object->transform() : nullptr;
    if (!t) return true;
    Frame f;
    if (!make_frame(ps, f)) return true;
    build_quads(r, ps, f, camera_basis(camera));
    const size_t nv = g_pos.size();
    if (nv == 0) return true;
    // The vertices are built in world space; take out what the options leave out of the transform.
    const bool with_position = (options & 2) != 0, with_rotation_scale = (options & 1) != 0;
    if (!with_position || !with_rotation_scale) {
        const Vector3 origin = t->position();
        const render::Matrix4 to_local = render::transform_local_to_world(t).inverse();
        for (Vector3& v : g_pos) {
            if (with_rotation_scale) v = v - origin;        // rotated and scaled, about the origin
            else if (with_position) v = to_local.vector(v);  // world position without rotation/scale
            else v = to_local.point(v);                      // local space
        }
    }
    static std::vector<uint8_t> colors;
    colors.resize(nv * 4);
    for (size_t i = 0; i < nv; i++) {
        const Color& c = g_col[i];
        const float ch[4] = {c.r, c.g, c.b, c.a};
        for (int k = 0; k < 4; k++) colors[i * 4 + k] = uint8_t(std::lround(std::clamp(ch[k], 0.0f, 1.0f) * 255.0f));
    }
    static std::vector<uint32_t> indices;
    indices.resize(nv / 4 * 6);
    for (size_t q = 0; q < nv / 4; q++) {
        const uint32_t b = uint32_t(q * 4);
        uint32_t* ix = &indices[q * 6];
        ix[0] = b; ix[1] = b + 1; ix[2] = b + 2;
        ix[3] = b; ix[4] = b + 2; ix[5] = b + 3;
    }
    out->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(g_pos.data()), int(nv), true);
    out->set_channel(3, gfx::AttribFormat::UNorm8, 4, colors.data(), int(nv));
    out->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(g_uv.data()), int(nv));
    out->set_indices(-1, 0, indices.data(), int(indices.size()), true, 0);
    return true;
}

}  // namespace radical::particles
