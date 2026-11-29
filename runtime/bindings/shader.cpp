// Icalls of Shader: property and tag ids, Shader.Find.
#include <unordered_map>

#include "core/log.h"
#include "render/material.h"
#include "render/objects.h"
#include "render/properties.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using namespace radical::render;
using managed::ManagedSpanWrapper;

RADICAL_ICALL("UnityEngine.Shader::PropertyToID_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", int32_t,
              shader_property_to_id, (ManagedSpanWrapper* name)) {
    return property_id(managed::to_utf8(name));
}

RADICAL_ICALL("UnityEngine.Shader::TagToID_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", int32_t, shader_tag_to_id,
              (ManagedSpanWrapper* name)) {
    // Tags have their own table in Unity; one table with distinct ids keeps the same semantics.
    static std::unordered_map<std::string, int32_t> ids;
    auto it = ids.emplace(managed::to_utf8(name), int32_t(ids.size() + 1)).first;
    return it->second;
}

RADICAL_ICALL("UnityEngine.Shader::set_globalRenderPipeline_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              shader_set_global_render_pipeline, (ManagedSpanWrapper* value)) {}

RADICAL_ICALL("UnityEngine.ResourcesAPIInternal::FindShaderByName_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", intptr_t,
              resources_find_shader_by_name, (ManagedSpanWrapper* name)) {
    std::string n = managed::to_utf8(name);
    Shader* s = find_shader(n);
    if (!s) RWARN("shader", "Shader.Find(\"%s\"): not found", n.c_str());
    return managed::return_object(s);
}
