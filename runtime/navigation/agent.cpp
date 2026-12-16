#include "navigation/agent.h"

#include "assets/assets.h"
#include "player/player.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"

namespace radical::navigation {
namespace {

struct AgentData {
    serialize::unity::PPtr game_object;
    bool enabled = true;
    AgentSettings settings;
};

#define FIELD(name, kind, member) RADICAL_SER_FIELD_OPT(AgentData, name, kind, settings.member)
const serialize::Field kFields[] = {
    RADICAL_SER_STRUCT_OPT(AgentData, "m_GameObject", game_object, &serialize::unity::PPtr::kFields),
    RADICAL_SER_FIELD_OPT(AgentData, "m_Enabled", Bool, enabled),
    FIELD("m_AgentTypeID", I32, agent_type),
    FIELD("m_Radius", F32, radius),
    FIELD("m_Speed", F32, speed),
    FIELD("m_Acceleration", F32, acceleration),
    FIELD("avoidancePriority", I32, avoidance_priority),
    FIELD("m_AngularSpeed", F32, angular_speed),
    FIELD("m_StoppingDistance", F32, stopping_distance),
    FIELD("m_AutoTraverseOffMeshLink", Bool, auto_traverse),
    FIELD("m_AutoBraking", Bool, auto_braking),
    FIELD("m_AutoRepath", Bool, auto_repath),
    FIELD("m_Height", F32, height),
    FIELD("m_BaseOffset", F32, base_offset),
    FIELD("m_WalkableMask", U32, area_mask),
    FIELD("m_ObstacleAvoidanceType", I32, avoidance_type),
};
#undef FIELD
const serialize::FieldTable kTable = {"NavMeshAgent", kFields, sizeof(kFields) / sizeof(kFields[0])};

Object* load_agent(serialize::ObjectHandle h) {
    AgentData data;
    if (!assets::db().load_into(h, kTable, &data)) return nullptr;
    auto* a = new Agent();
    a->managed_class = assets::engine_class(int32_t(ClassID::NavMeshAgent));
    a->enabled = data.enabled;
    a->settings = data.settings;
    assets::adopt(h, a);
    if (!data.game_object.null()) assets::load(h.file, data.game_object);
    return a;
}

Component* make_agent() { return new Agent(); }

Component* clone_agent(const Component* source) {
    const auto* original = fast_object_cast<Agent>(source);
    if (!original) return nullptr;
    auto* a = new Agent();
    a->enabled = original->enabled;
    a->settings = original->settings;
    return a;
}

const bool g_registered = [] {
    assets::register_factory(ClassID::NavMeshAgent, load_agent);
    player::register_component_maker("UnityEngine.AI.NavMeshAgent", make_agent, clone_agent,
                                     [](Component* c) { static_cast<Agent*>(c)->place_added(); });
    return true;
}();

}  // namespace
}  // namespace radical::navigation
