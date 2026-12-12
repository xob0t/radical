// Per-frame state checksum (state_hash.h). Reads engine state only: no managed calls, no lazy creation, nothing a
// game can see.
#include "player/state_hash.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "animation/animation.h"
#include "animation/objects.h"
#include "core/log.h"
#include "core/math.h"
#include "core/object.h"
#include "core/platform.h"
#include "physics2d/physics2d.h"
#include "player/player.h"
#include "player/state_hash_core.h"

namespace radical::player::state_hash {

bool g_on = false;
bool g_fixed = false;
KeyBy g_key = KeyBy::Id;

namespace {

std::FILE* g_file = nullptr;
std::vector<int> g_detail_frames;  // sorted
std::vector<Entry> g_entries;
std::vector<float> g_ms;  // each record's cost, for the run's summary

bool is_detail_frame(int frame) {
    for (int f : g_detail_frames)
        if (f == frame) return true;
    return false;
}

std::string path_of(const GameObject* go) {
    if (!go) return std::string();
    const Transform* t = go->transform();
    if (!t) return go->name.str();
    std::vector<const Transform*> chain;
    for (const Transform* cur = t; cur; cur = cur->parent) chain.push_back(cur);
    std::string out;
    for (size_t i = chain.size(); i-- > 0;) {
        if (!out.empty()) out += '/';
        const GameObject* g = chain[i]->game_object;
        out += g ? g->name.str() : std::string("?");
    }
    return out;
}

// World poses, composed root first and kept for the rest of one record, so a deep hierarchy costs one step a
// Transform rather than a walk of its parents for each of position, rotation and scale. Composed as Unity's
// TRS matrices do for the position and rotation; the scale is the component product of the local scales (Unity's
// lossyScale without its skew correction). A checksum only needs the same bits from the same state.
struct WorldPose {
    Vector3 p;
    Quaternion r;
    Vector3 s;
    uint32_t stamp = 0;
};
std::vector<WorldPose> g_world;  // by Object::slot
uint32_t g_stamp = 0;

// FNV-1a of a GameObject's path from the root (names joined by '/'), kept for one record like the world poses.
struct PathHash {
    uint32_t h = 0;
    uint32_t stamp = 0;
};
std::vector<PathHash> g_paths;  // by Object::slot

uint32_t fnv(uint32_t h, const std::string& s) {
    for (unsigned char c : s) h = (h ^ c) * 16777619u;
    return h;
}

uint32_t path_hash(const Transform* t) {
    if (t->slot >= g_paths.size()) g_paths.resize(size_t(t->slot) + 1024);
    if (g_paths[t->slot].stamp == g_stamp) return g_paths[t->slot].h;
    uint32_t h = t->parent ? fnv(path_hash(t->parent), "/") : 2166136261u;
    h = fnv(h, t->game_object ? t->game_object->name.str() : std::string("?"));
    g_paths[t->slot] = {h, g_stamp};
    return h;
}

uint32_t path_hash_of(const GameObject* go) {
    const Transform* t = go ? go->transform() : nullptr;
    return t ? path_hash(t) : 0;
}

const WorldPose& world_pose(const Transform* t) {
    if (t->slot >= g_world.size()) g_world.resize(size_t(t->slot) + 1024);
    WorldPose& w = g_world[t->slot];
    if (w.stamp == g_stamp) return w;
    const Vector3 lp = (t->class_id == ClassID::Transform) ? t->local_position : t->effective_local_position();
    if (!t->parent) {
        w.p = lp, w.r = t->local_rotation, w.s = t->local_scale;
    } else {
        // world_pose may grow g_world: take the parent's by value before writing ours.
        const WorldPose pw = world_pose(t->parent);
        WorldPose& me = g_world[t->slot];
        const Vector3 d = rotate(pw.r, Vector3{pw.s.x * lp.x, pw.s.y * lp.y, pw.s.z * lp.z});
        me.p = {pw.p.x + d.x, pw.p.y + d.y, pw.p.z + d.z};
        me.r = pw.r * t->local_rotation;
        me.s = {pw.s.x * t->local_scale.x, pw.s.y * t->local_scale.y, pw.s.z * t->local_scale.z};
        me.stamp = g_stamp;
        return me;
    }
    w.stamp = g_stamp;
    return w;
}

bool live(const Object* o) { return o && !o->destroyed && !o->destroying; }

// A prefab's objects loaded as an asset (a scene's reference to it) are in no scene and never simulated, though the
// prefab's root is active: only scene and run-time objects count.
bool asset(const GameObject* go) { return go && go->persistent_asset; }

void collect() {
    g_entries.clear();
    {
        Entry e;
        e.kind = Kind::Globals;
        e.add(uint32_t(state.frame_count));
        e.add_double(state.time);
        e.add_double(state.fixed_time);
        uint32_t rs[4];
        random_state_words(rs);
        for (uint32_t w : rs) e.add(w);
        g_entries.push_back(e);
    }
    {
        ObjectSnapshot gos = objects_of_class_raw(ClassID::GameObject);
        g_entries.reserve(gos.size() + 64);
        g_stamp++;
        for (Object* o : gos) {
            const GameObject* go = static_cast<const GameObject*>(o);
            if (!live(go) || asset(go) || !go->active_in_hierarchy()) continue;
            const Transform* t = go->transform();
            if (!t) continue;
            const WorldPose& w = world_pose(t);
            Entry e;
            e.kind = Kind::GameObject;
            e.id = go->instance_id;
            if (g_key == KeyBy::Path) e.path = path_hash(t);
            e.add_float(w.p.x), e.add_float(w.p.y), e.add_float(w.p.z);
            e.add_float(w.r.x), e.add_float(w.r.y), e.add_float(w.r.z), e.add_float(w.r.w);
            e.add_float(w.s.x), e.add_float(w.s.y), e.add_float(w.s.z);
            g_entries.push_back(e);
        }
    }
    {
        ObjectSnapshot rbs = objects_of_class_raw(ClassID::Rigidbody2D);
        for (Object* o : rbs) {
            physics2d::Rigidbody2D* rb = static_cast<physics2d::Rigidbody2D*>(o);
            if (!live(rb) || !rb->simulated || !rb->game_object || asset(rb->game_object) ||
                !rb->game_object->active_in_hierarchy())
                continue;
            Entry e;
            e.kind = Kind::Rigidbody2D;
            e.id = rb->instance_id;
            if (g_key == KeyBy::Path) e.path = path_hash_of(rb->game_object);
            const physics2d::Pose pose = physics2d::body_pose(rb);
            const Vector2 v = physics2d::body_velocity(rb);
            e.add_float(pose.x), e.add_float(pose.y), e.add_float(pose.angle);
            e.add_float(v.x), e.add_float(v.y), e.add_float(physics2d::body_angular_velocity(rb));
            g_entries.push_back(e);
        }
    }
    {
        ObjectSnapshot anims = objects_of_class_raw(ClassID::Animator);
        for (Object* o : anims) {
            const Animator* a = static_cast<const Animator*>(o);
            if (!live(a) || !a->enabled || !a->game_object || asset(a->game_object) ||
                !a->game_object->active_in_hierarchy())
                continue;
            struct Ctx {
                int32_t id;
                uint32_t path;
            } ctx{a->instance_id, g_key == KeyBy::Path ? path_hash_of(a->game_object) : 0u};
            anim::peek_layer_states(
                a,
                [](void* c, int32_t layer, int32_t full_path_hash, float time) {
                    Entry e;
                    e.kind = Kind::Animator;
                    e.id = static_cast<Ctx*>(c)->id;
                    e.path = static_cast<Ctx*>(c)->path;
                    e.sub = layer;
                    e.add(uint32_t(full_path_hash));
                    e.add_float(time);
                    g_entries.push_back(e);
                },
                &ctx);
        }
    }
    sort_entries(g_entries, g_key);
}

const GameObject* owner_of(const Entry& e) {
    if (e.kind == Kind::Globals) return nullptr;
    Object* o = find_object(e.id);
    if (!o) return nullptr;
    if (o->class_id == ClassID::GameObject) return static_cast<GameObject*>(o);
    return o->is_component() ? static_cast<Component*>(o)->game_object : nullptr;
}

}  // namespace

void init(const std::string& run_dir) {
    const char* v = std::getenv("RADICAL_STATE_HASH");
    if (!v || !*v || std::strcmp(v, "0") == 0) return;
    g_fixed = std::strcmp(v, "fixed") == 0;
    if (!g_fixed && std::strcmp(v, "1") != 0) {
        RWARN("state", "RADICAL_STATE_HASH=%s: expected 1 or fixed; using 1", v);
    }
    if (const char* k = std::getenv("RADICAL_STATE_HASH_KEY"); k && *k) {
        if (std::strcmp(k, "path") == 0)
            g_key = KeyBy::Path;
        else if (std::strcmp(k, "id") != 0)
            RWARN("state", "RADICAL_STATE_HASH_KEY=%s: expected id or path; using id", k);
    }
    if (const char* d = std::getenv("RADICAL_STATE_HASH_DETAIL")) {
        for (const char* p = d; *p;) {
            char* end = nullptr;
            const long f = std::strtol(p, &end, 10);
            if (end == p) {
                RWARN("state", "RADICAL_STATE_HASH_DETAIL=%s: expected frame numbers split by commas", d);
                break;
            }
            g_detail_frames.push_back(int(f));
            p = end;
            while (*p == ',' || *p == ' ' || *p == ';') p++;
        }
    }
    const std::string path = (run_dir.empty() ? std::string() : run_dir + "/") + "state.tsv";
    g_file = std::fopen(path.c_str(), "wb");
    if (!g_file) {
        RERROR("state", "RADICAL_STATE_HASH: cannot create %s", path.c_str());
        g_fixed = false;
        return;
    }
    g_on = true;
    RLOG("state", "state hash on (%s, keyed by %s): %s", g_fixed ? "every frame and FixedUpdate step" : "every frame",
         g_key == KeyBy::Path ? "path" : "instance id", path.c_str());
}

void record(int frame, int step) {
    if (!g_file) return;
    const double t0 = platform::now();
    collect();
    const uint64_t h = hash_entries(g_entries, g_key);
    const std::string line = state_line(frame, step, h, g_entries.size());
    std::fputs(line.c_str(), g_file);
    std::fputc('\n', g_file);
    if (is_detail_frame(frame)) {
        for (const Entry& e : g_entries) {
            const std::string d = detail_line(frame, step, e, path_of(owner_of(e)));
            std::fputs(d.c_str(), g_file);
            std::fputc('\n', g_file);
        }
    }
    g_ms.push_back(float((platform::now() - t0) * 1000));
}

void shutdown() {
    if (!g_file) return;
    std::fclose(g_file);
    g_file = nullptr;
    g_on = g_fixed = false;
    g_key = KeyBy::Id;
    if (!g_ms.empty()) {
        double sum = 0;
        for (float v : g_ms) sum += v;
        const size_t n = g_ms.size();
        std::sort(g_ms.begin(), g_ms.end());
        RLOG("state", "state hash: %zu records, cost p50 %.3f p99 %.3f max %.3f mean %.3f ms", n, g_ms[n / 2],
             g_ms[std::min(n - 1, n * 99 / 100)], g_ms[n - 1], sum / double(n));
    }
}

}  // namespace radical::player::state_hash
