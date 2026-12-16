#include "navigation/surface.h"

#include <algorithm>
#include <iterator>

#include "assets/assets.h"
#include "core/log.h"
#include "serialize/asset_db.h"

namespace radical::navigation {
namespace {

namespace ser = serialize;
namespace u = serialize::unity;

const ser::Field settings_fields[] = {
    {"m_NavMeshData", ser::FieldKind::Struct, 0, &u::PPtr::kFields},
};
const ser::FieldTable settings_table{"NavMeshSettings", settings_fields, std::size(settings_fields)};

const ser::Field tile_fields[] = {{"m_MeshData", ser::FieldKind::Bytes, 0}};
const ser::FieldTable tile_table{"NavMeshTileData", tile_fields, std::size(tile_fields)};
using Tiles = decltype(Bake::tiles);
const ser::ArrayOps tiles{&tile_table, ser::vec_resize<Tiles>, ser::vec_at<Tiles>};

const ser::Field data_fields[] = {
    RADICAL_SER_ARRAY(Bake, "m_NavMeshTiles", tiles, &tiles),
    RADICAL_SER_FIELD(Bake, "m_NavMeshBuildSettings.agentHeight", F32, height),
    RADICAL_SER_FIELD(Bake, "m_NavMeshBuildSettings.agentRadius", F32, radius),
    RADICAL_SER_FIELD(Bake, "m_NavMeshBuildSettings.agentClimb", F32, climb),
    RADICAL_SER_FIELD(Bake, "m_NavMeshBuildSettings.tileSize", I32, tile_size),
    RADICAL_SER_FIELD(Bake, "m_NavMeshBuildSettings.cellSize", F32, cell_size),
    RADICAL_SER_FIELD(Bake, "m_AgentTypeID|m_NavMeshBuildSettings.agentTypeID", I32, agent_type),
    RADICAL_SER_STRUCT(Bake, "m_Position", position, &u::Vector3::kFields),
    RADICAL_SER_STRUCT(Bake, "m_Rotation", rotation, &u::Quaternion::kFields),
};
const ser::FieldTable data_table{"NavMeshData", data_fields, std::size(data_fields)};

const ser::Field area_fields[] = {{"cost", ser::FieldKind::F32, 0}};
const ser::FieldTable area_table{"NavMeshArea", area_fields, std::size(area_fields)};
using Costs = std::vector<float>;
const ser::ArrayOps areas{&area_table, ser::vec_resize<Costs>, ser::vec_at<Costs>};
const ser::Field project_fields[] = {{"areas", ser::FieldKind::Array, 0, nullptr, &areas}};
const ser::FieldTable project_table{"NavMeshProjectSettings", project_fields, std::size(project_fields)};

void load_costs(Surface& surface) {
    auto* file = assets::db().file("globalgamemanagers");
    if (!file) return;
    for (const auto& obj : file->objects()) {
        if (file->object_class_id(obj) != 126) continue;
        Costs costs;
        if (assets::db().load_into({file, &obj}, project_table, &costs))
            std::copy_n(costs.begin(), std::min(costs.size(), std::size(surface.costs)), surface.costs);
        break;
    }
}

}  // namespace

std::shared_ptr<Surface> load_settings(ser::ObjectHandle settings) {
    u::PPtr ptr;
    auto& db = assets::db();
    if (!settings || settings.class_id() != kNavMeshSettings ||
        !db.load_into(settings, settings_table, &ptr) || ptr.null()) return {};
    auto data = db.resolve(settings.file, ptr);
    Bake bake;
    if (!data || data.class_id() != 238 || !db.load_into(data, data_table, &bake)) {
        RWARN("navmesh", "%s: cannot read referenced NavMeshData", settings.file->name().c_str());
        return {};
    }
    if (bake.tiles.empty()) return {};
    auto surface = decode(bake);
    if (!surface) {
        RWARN("navmesh", "%s: invalid or unsupported NavMeshData (path %lld)", data.file->name().c_str(),
              (long long)data.path_id());
        return {};
    }
    load_costs(*surface);
    RLOG("navmesh", "%s: %zu baked tiles for agent type %d", settings.file->name().c_str(),
         bake.tiles.size(), bake.agent_type);
    return surface;
}

}  // namespace radical::navigation
