// Shared Unity icall marshalling types and helpers: BlittableArrayWrapper / BlittableListWrapper /
// NativeOwnedMemory, Bounds, and common managed class lookups.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "core/math.h"
#include "scripting/managed.h"

namespace radical::bindings {

using managed::BlittableArrayWrapper;
using managed::ManagedSpanWrapper;

// UnityEngine.Bindings.BlittableArrayWrapper.UpdateFlags.
namespace BlittableUpdateFlags {
constexpr int32_t kNoUpdateNeeded = 0;
constexpr int32_t kSizeChanged = 1;
constexpr int32_t kDataIsNativePointer = 2;
constexpr int32_t kDataIsNativeOwnedMemory = 3;
constexpr int32_t kDataIsEmpty = 4;
}  // namespace BlittableUpdateFlags

// UnityEngine.Bindings.BindingsAllocator.NativeOwnedMemory: what BlittableArrayWrapper::data points
// at when update_flags == BlittableUpdateFlags::kDataIsNativeOwnedMemory.
struct NativeOwnedMemory {
    void* data;
};

// UnityEngine.Bindings.BlittableListWrapper.
struct BlittableListWrapper {
    BlittableArrayWrapper array;
    int32_t list_size;
};

// UnityEngine.Bounds (center + extents).
struct Bounds {
    Vector3 center;
    Vector3 extents;
};
static_assert(sizeof(Bounds) == 24, "UnityEngine.Bounds layout");

// Fills a BlittableArrayWrapper with one bindings_malloc'd NativeOwnedMemory block holding a copy
// of `count` elements of `elem_bytes` bytes each (or marks it empty when count == 0).
inline void fill_blittable_array(BlittableArrayWrapper* ret, const void* src, size_t count, size_t elem_bytes) {
    if (!ret) return;
    ret->data = nullptr;
    ret->size = 0;
    ret->update_flags = BlittableUpdateFlags::kDataIsEmpty;
    if (!src || count == 0 || elem_bytes == 0) return;
    auto* block = static_cast<uint8_t*>(managed::bindings_malloc(sizeof(NativeOwnedMemory) + count * elem_bytes));
    auto* payload = block + sizeof(NativeOwnedMemory);
    std::memcpy(payload, src, count * elem_bytes);
    reinterpret_cast<NativeOwnedMemory*>(block)->data = payload;
    ret->data = block;
    ret->size = int32_t(count);
    ret->update_flags = BlittableUpdateFlags::kDataIsNativeOwnedMemory;
}

template <class T>
inline void fill_blittable_array(BlittableArrayWrapper* ret, const std::vector<T>& items) {
    fill_blittable_array(ret, items.data(), items.size(), sizeof(T));
}

template <class T>
inline int32_t fill_blittable_list(BlittableListWrapper* w, const std::vector<T>& items) {
    if (!w) return 0;
    const int32_t n = int32_t(items.size());
    if (w->array.data && w->array.size >= n) {
        if (n) std::memcpy(w->array.data, items.data(), size_t(n) * sizeof(T));
        w->list_size = n;
        w->array.update_flags = BlittableUpdateFlags::kSizeChanged;
        return n;
    }
    fill_blittable_array(&w->array, items);
    w->list_size = n;
    return n;
}

template <class T>
inline int32_t fill_span(ManagedSpanWrapper* span, const std::vector<T>& items) {
    if (!span || !span->begin || span->length <= 0) return 0;
    const int32_t n = std::min<int32_t>(span->length, int32_t(items.size()));
    std::memcpy(span->begin, items.data(), size_t(n) * sizeof(T));
    return n;
}

inline Il2CppClass* class_of(Il2CppReflectionType* type) {
    return type ? il2cpp::il2cpp_class_from_system_type(type) : nullptr;
}

inline Il2CppClass* string_class() {
    static Il2CppClass* k = managed::find_class("System", "String");
    return k;
}

inline Il2CppArray* string_array(const std::vector<std::string>& v) {
    Il2CppClass* k = string_class();
    if (!k) return nullptr;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(k, v.size());
    if (!arr) return nullptr;
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(arr));
    for (size_t i = 0; i < v.size(); i++)
        managed::store_ref(reinterpret_cast<Il2CppObject*>(arr), &slots[i],
                           reinterpret_cast<Il2CppObject*>(il2cpp::il2cpp_string_new_len(v[i].data(), uint32_t(v[i].size()))));
    return arr;
}

}  // namespace radical::bindings
