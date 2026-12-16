// Synthetic script metadata shared by the fixed-step message tests.
#pragma once

#include <cstdlib>

#include "player/player.h"
#include "scripting/managed.h"

namespace radical::test {
namespace {

int listener, collider;

void install_listeners() {
    using namespace il2cpp;
    il2cpp_class_get_name = [](Il2CppClass*) { return "Listener"; };
    il2cpp_class_get_namespace = [](Il2CppClass*) { return "Test"; };
    il2cpp_class_get_parent = il2cpp_class_get_declaring_type = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
    il2cpp_class_get_methods = [](Il2CppClass*, void** it) -> const MethodInfo* {
        static const char* names[] = {"OnTriggerEnter", "OnTriggerStay", "OnTriggerExit",
                                      "OnCollisionEnter", "OnCollisionStay", "OnCollisionExit"};
        auto i = reinterpret_cast<uintptr_t>(*it);
        if (i == std::size(names)) return nullptr;
        *it = reinterpret_cast<void*>(i + 1);
        return reinterpret_cast<const MethodInfo*>(names[i]);
    };
    il2cpp_method_get_name = [](const MethodInfo* method) { return reinterpret_cast<const char*>(method); };
    il2cpp_method_get_param_count = [](const MethodInfo*) { return 1u; };
    il2cpp_method_get_param = [](const MethodInfo*, uint32_t) -> const Il2CppType* { return nullptr; };
    il2cpp_type_is_byref = [](const Il2CppType*) { return false; };
    il2cpp_method_is_instance = [](const MethodInfo*) { return true; };
    il2cpp_gc_alloc_fixed = [](size_t n) { return std::calloc(1, n); };
    il2cpp_gc_wbarrier_set_field = [](Il2CppObject*, void** dst, void* value) { *dst = value; };
    il2cpp_object_new = [](const Il2CppClass*) { return static_cast<Il2CppObject*>(std::calloc(1, 128)); };
}

template<class T>
T* add(GameObject* go) {
    auto* c = new T();
    go->add_component(c);
    c->managed_class = reinterpret_cast<Il2CppClass*>(&collider);
    return c;
}

MonoBehaviour* listen(GameObject* go) {
    auto* mb = add<MonoBehaviour>(go);
    mb->managed_class = reinterpret_cast<Il2CppClass*>(&listener);
    mb->did_awake = true;
    return mb;
}

}  // namespace
}  // namespace radical::test
