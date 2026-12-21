// Forwarding macros for Unity 2020 direct icalls (managed Il2CppObject* receiver) that delegate
// directly to a Unity 6 native-pointer (intptr_t) icall via managed::cached_ptr(self).
#pragma once

#include "scripting/icalls.h"
#include "scripting/managed.h"

// Value-returning forwarders (0..3 trailing arguments passed through unchanged).
#define RADICAL_DIRECT_CALL0(icall, ret, fn, target)                                              \
    RADICAL_ICALL(icall, ret, fn, (Il2CppObject* self)) {                                         \
        return target(::radical::managed::cached_ptr(self));                                      \
    }

#define RADICAL_DIRECT_CALL1(icall, ret, fn, target, T1)                                          \
    RADICAL_ICALL(icall, ret, fn, (Il2CppObject* self, T1 a1)) {                                  \
        return target(::radical::managed::cached_ptr(self), a1);                                  \
    }

#define RADICAL_DIRECT_CALL2(icall, ret, fn, target, T1, T2)                                      \
    RADICAL_ICALL(icall, ret, fn, (Il2CppObject* self, T1 a1, T2 a2)) {                           \
        return target(::radical::managed::cached_ptr(self), a1, a2);                              \
    }

#define RADICAL_DIRECT_CALL3(icall, ret, fn, target, T1, T2, T3)                                  \
    RADICAL_ICALL(icall, ret, fn, (Il2CppObject* self, T1 a1, T2 a2, T3 a3)) {                    \
        return target(::radical::managed::cached_ptr(self), a1, a2, a3);                          \
    }

// Void-returning forwarders (0..4 trailing arguments passed through unchanged).
#define RADICAL_DIRECT_VOID0(icall, fn, target)                                                   \
    RADICAL_ICALL(icall, void, fn, (Il2CppObject* self)) {                                        \
        target(::radical::managed::cached_ptr(self));                                             \
    }

#define RADICAL_DIRECT_VOID1(icall, fn, target, T1)                                               \
    RADICAL_ICALL(icall, void, fn, (Il2CppObject* self, T1 a1)) {                                 \
        target(::radical::managed::cached_ptr(self), a1);                                         \
    }

#define RADICAL_DIRECT_VOID2(icall, fn, target, T1, T2)                                           \
    RADICAL_ICALL(icall, void, fn, (Il2CppObject* self, T1 a1, T2 a2)) {                          \
        target(::radical::managed::cached_ptr(self), a1, a2);                                     \
    }

#define RADICAL_DIRECT_VOID3(icall, fn, target, T1, T2, T3)                                       \
    RADICAL_ICALL(icall, void, fn, (Il2CppObject* self, T1 a1, T2 a2, T3 a3)) {                   \
        target(::radical::managed::cached_ptr(self), a1, a2, a3);                                 \
    }

#define RADICAL_DIRECT_VOID4(icall, fn, target, T1, T2, T3, T4)                                   \
    RADICAL_ICALL(icall, void, fn, (Il2CppObject* self, T1 a1, T2 a2, T3 a3, T4 a4)) {            \
        target(::radical::managed::cached_ptr(self), a1, a2, a3, a4);                             \
    }

// Property getter / setter / paired property shorthands.
#define RADICAL_DIRECT_GET(icall, ret, fn, target) RADICAL_DIRECT_CALL0(icall, ret, fn, target)
#define RADICAL_DIRECT_SET(icall, fn, target, T1) RADICAL_DIRECT_VOID1(icall, fn, target, T1)

#define RADICAL_DIRECT_PROP(cls, prop, type, cs_type, get_target, set_target)                     \
    RADICAL_DIRECT_GET(cls "::get_" #prop "()", type, get_target##_direct, get_target)            \
    RADICAL_DIRECT_SET(cls "::set_" #prop "(" cs_type ")", set_target##_direct, set_target, type)

// Object-wrapping getters (managed::wrapper_of on native result) and object-unwrapping setters.
#define RADICAL_DIRECT_GET_OBJ(icall, fn, target)                                                 \
    RADICAL_ICALL(icall, Il2CppObject*, fn, (Il2CppObject* self)) {                               \
        return ::radical::managed::wrapper_of(target(::radical::managed::cached_ptr(self)));      \
    }

#define RADICAL_DIRECT_CALL1_OBJ(icall, fn, target, T1)                                           \
    RADICAL_ICALL(icall, Il2CppObject*, fn, (Il2CppObject* self, T1 a1)) {                        \
        return ::radical::managed::wrapper_of(target(::radical::managed::cached_ptr(self), a1));  \
    }

#define RADICAL_DIRECT_SET_OBJ(icall, fn, target)                                                 \
    RADICAL_ICALL(icall, void, fn, (Il2CppObject* self, Il2CppObject* value)) {                   \
        target(::radical::managed::cached_ptr(self), ::radical::managed::cached_ptr(value));      \
    }

#define RADICAL_DIRECT_VOID_OBJ1(icall, fn, target, T2)                                           \
    RADICAL_ICALL(icall, void, fn, (Il2CppObject* self, Il2CppObject* obj, T2 a2)) {              \
        target(::radical::managed::cached_ptr(self), ::radical::managed::cached_ptr(obj), a2);    \
    }
