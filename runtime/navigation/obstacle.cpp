#include "navigation/obstacle.h"

#include <algorithm>
#include <cmath>

#include "assets/assets.h"
#include "core/class_cache.h"
#include "core/unity_math.h"
#include "player/active.h"
#include "player/player.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"

namespace radical::navigation {
namespace {

namespace u = serialize::unity;
struct ObstacleData {
    u::PPtr game_object;
    bool enabled = true;
    ObstacleSettings settings;
};

const serialize::Field fields[] = {
    RADICAL_SER_STRUCT_OPT(ObstacleData, "m_GameObject", game_object, &u::PPtr::kFields),
    RADICAL_SER_FIELD_OPT(ObstacleData, "m_Enabled", Bool, enabled),
    RADICAL_SER_FIELD_OPT(ObstacleData, "m_Shape", I32, settings.shape),
    RADICAL_SER_STRUCT_OPT(ObstacleData, "m_Extents", settings.extents, &u::Vector3::kFields),
    RADICAL_SER_STRUCT_OPT(ObstacleData, "m_Center", settings.center, &u::Vector3::kFields),
    RADICAL_SER_FIELD_OPT(ObstacleData, "m_Carve", Bool, settings.carve),
    RADICAL_SER_FIELD_OPT(ObstacleData, "m_CarveOnlyStationary", Bool, settings.only_stationary),
    RADICAL_SER_FIELD_OPT(ObstacleData, "m_MoveThreshold", F32, settings.move_threshold),
    RADICAL_SER_FIELD_OPT(ObstacleData, "m_TimeToStationary", F32, settings.time_to_stationary),
};
const serialize::FieldTable table{"NavMeshObstacle", fields, std::size(fields)};

Object* load_obstacle(serialize::ObjectHandle h) {
    ObstacleData data;
    if (!assets::db().load_into(h, table, &data)) return nullptr;
    auto* o = new Obstacle();
    o->managed_class = assets::engine_class(int32_t(ClassID::NavMeshObstacle));
    o->enabled = data.enabled;
    o->settings = data.settings;
    assets::adopt(h, o);
    if (!data.game_object.null()) assets::load(h.file, data.game_object);
    return o;
}

Component* clone_obstacle(const Component* source) {
    const auto* original = fast_object_cast<Obstacle>(source);
    if (!original) return nullptr;
    auto* copy = new Obstacle();
    copy->settings = original->settings;
    copy->enabled = original->enabled;
    return copy;
}

const bool registered = [] {
    assets::register_factory(ClassID::NavMeshObstacle, load_obstacle);
    player::register_component_maker("UnityEngine.AI.NavMeshObstacle", []() -> Component* { return new Obstacle(); },
                                    clone_obstacle);
    return true;
}();

#ifdef RADICAL_NAVMESH
ClassCache<Obstacle> obstacles(ClassID::NavMeshObstacle);

bool same(Vector3 a, Vector3 b) { return a.x == b.x && a.y == b.y && a.z == b.z; }
bool same_shape(const CarveBox& a, const CarveBox& b) {
    const auto& q = a.rotation;
    const auto& r = b.rotation;
    return a.shape == b.shape && same(a.half_extents, b.half_extents) &&
           q.x == r.x && q.y == r.y && q.z == r.z && q.w == r.w;
}
#endif

}  // namespace

#ifdef RADICAL_NAVMESH
bool Obstacle::step(float dt, CarveBox& box) {
    if (!enabled || destroying || persistent_asset || !player::active_in_hierarchy_for_scripts(game_object) ||
        game_object->destroying || !game_object->transform() || !settings.carve ||
        (settings.shape != 0 && settings.shape != 1)) {
        tracking = false;
        cached_global_tgen = 0;
        cached_tr_ver = 0;
        return false;
    }
    const auto* t = game_object->transform();
    const uint64_t g_tgen = transform_change_generation();
    const uint64_t tr_ver = t->parent ? 0 : t->transform_version;
    if (tracking && remaining <= 0 &&
        (cached_global_tgen == g_tgen || (tr_ver != 0 && cached_tr_ver == tr_ver)) &&
        cached_shape == settings.shape && same(cached_center, settings.center) &&
        same(cached_extents, settings.extents) && cached_only_stationary == settings.only_stationary) {
        box = last;
        return true;
    }
    Vector3 world_center{}, scale{};
    Quaternion world_rot{};
    t->world_point_rot_lossy_scale(settings.center, world_center, world_rot, scale);
    const auto& e = settings.extents;
    Vector3 half_extents{std::abs(e.x * scale.x), std::abs(e.y * scale.y), std::abs(e.z * scale.z)};
    if (settings.shape == 0) {
        // Unity capsules stay circular in XZ using the larger horizontal scale axis.
        const float r = std::abs(e.x) * std::max(std::abs(scale.x), std::abs(scale.z));
        half_extents.x = r;
        half_extents.z = r;
    }
    const CarveBox current{world_center, half_extents, world_rot, settings.shape};
    if (!tracking) {
        // Obstacles loaded with the scene start stationary.
        tracking = true;
        last = current;
        remaining = 0;
    } else if (!same_shape(last, current) ||
               (!same(last.center, current.center) &&
                unity_math::length(unity_math::sub(last.center, current.center)) > std::max(0.f, settings.move_threshold))) {
        last = current;
        remaining = settings.only_stationary ? settings.time_to_stationary : 0;
    } else if (remaining > 0) {
        remaining -= std::max(0.f, dt);
    }
    cached_global_tgen = g_tgen;
    cached_tr_ver = tr_ver;
    cached_shape = settings.shape;
    cached_center = settings.center;
    cached_extents = settings.extents;
    cached_only_stationary = settings.only_stationary;
    if (remaining > 0 && settings.only_stationary) return false;
    box = last;
    return true;
}

void update_obstacles(float dt) {
    // The backend compares the box values before rebuilding affected surfaces.
    static std::vector<CarveBox> current;
    static bool had_boxes = false;
    const auto& view = obstacles.view();
    if (view.empty()) {
        if (had_boxes) {
            current.clear();
            set_carve_boxes(current);
            had_boxes = false;
        }
        return;
    }
    current.clear();
    for (Obstacle* obstacle : view) {
        CarveBox box;
        if (obstacle->step(dt, box)) current.push_back(box);
    }
    had_boxes = !current.empty();
    set_carve_boxes(current);
}
#endif

}  // namespace radical::navigation
