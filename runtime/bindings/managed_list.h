// A managed System.Collections.Generic.List<T> of a blittable struct, read and written in place through its fields
// (_items, _size, _version), for icalls that take the list object itself (TextGenerator's GetVerticesInternal,
// CanvasRenderer's UIVertex streams).
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include "core/log.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "core/mutex.h"

namespace radical::bindings {

struct ListLayout {
    size_t items = 0, size = 0, version = 0;
    bool has_version = false;
    Il2CppClass* elem = nullptr;
    int elem_size = 0;
};

// The field offsets and element class of a List<T> class, or null when `k` isn't one.
inline const ListLayout* list_layout(Il2CppClass* k) {
    static platform::Mutex mu;
    static std::unordered_map<Il2CppClass*, ListLayout> cache;
    if (!k) return nullptr;
    std::lock_guard<platform::Mutex> lock(mu);
    if (auto it = cache.find(k); it != cache.end()) return it->second.elem ? &it->second : nullptr;
    ListLayout l;
    FieldInfo* items = il2cpp::il2cpp_class_get_field_from_name(k, "_items");
    FieldInfo* size = il2cpp::il2cpp_class_get_field_from_name(k, "_size");
    if (items && size) {
        l.items = il2cpp::il2cpp_field_get_offset(items);
        l.size = il2cpp::il2cpp_field_get_offset(size);
        if (FieldInfo* v = il2cpp::il2cpp_class_get_field_from_name(k, "_version")) {
            l.has_version = true;
            l.version = il2cpp::il2cpp_field_get_offset(v);
        }
        if (Il2CppClass* arr = il2cpp::il2cpp_class_from_type(il2cpp::il2cpp_field_get_type(items))) {
            l.elem = il2cpp::il2cpp_class_get_element_class(arr);
            l.elem_size = l.elem ? il2cpp::il2cpp_class_array_element_size(l.elem) : 0;
        }
    }
    auto& stored = cache[k] = l;
    return stored.elem ? &stored : nullptr;
}

// The layout of `list` when it is a List<T> whose element is `elem_bytes` long, else null (once a warning per `what`).
inline const ListLayout* list_of(Il2CppObject* list, size_t elem_bytes, const char* what) {
    if (!list) return nullptr;
    const ListLayout* l = list_layout(il2cpp::il2cpp_object_get_class(list));
    if (!l || l->elem_size != int(elem_bytes)) {
        RWARN_ONCE_KEY("bindings", what, "%s: a List<> whose element isn't the %zu-byte struct expected; left alone",
                       what, elem_bytes);
        return nullptr;
    }
    return l;
}

// The list's elements (`count` of them; null when there are none or it isn't such a list).
template <class T>
const T* read_list(Il2CppObject* list, size_t& count, const char* what) {
    count = 0;
    const ListLayout* l = list_of(list, sizeof(T), what);
    if (!l) return nullptr;
    auto* base = reinterpret_cast<uint8_t*>(list);
    int32_t n = 0;
    std::memcpy(&n, base + l->size, 4);
    Il2CppArray* arr = *reinterpret_cast<Il2CppArray**>(base + l->items);
    if (n <= 0 || !arr) return nullptr;
    count = std::min<size_t>(size_t(n), il2cpp::il2cpp_array_length(arr));
    return static_cast<const T*>(managed::array_data(arr));
}

// Makes the list hold exactly `n` elements (its array grown when too small; the elements are left for the caller to
// write) and returns them, or null when it isn't such a list.
template <class T>
T* resize_list(Il2CppObject* list, size_t n, const char* what) {
    const ListLayout* l = list_of(list, sizeof(T), what);
    if (!l) return nullptr;
    auto* base = reinterpret_cast<uint8_t*>(list);
    Il2CppArray* arr = *reinterpret_cast<Il2CppArray**>(base + l->items);
    if (n > 0 && (!arr || il2cpp::il2cpp_array_length(arr) < n)) {
        // Grown geometrically, as List<T> grows: a list refilled every frame (typewriter text, an animated mesh
        // effect) stops reallocating once it reaches its size.
        const size_t have = arr ? il2cpp::il2cpp_array_length(arr) : 0;
        arr = il2cpp::il2cpp_array_new(l->elem, std::max<size_t>({n, have * 2, 4}));
        managed::store_ref(list, base + l->items, reinterpret_cast<Il2CppObject*>(arr));
    }
    const int32_t count = int32_t(n);
    std::memcpy(base + l->size, &count, 4);
    if (l->has_version) {
        int32_t ver;
        std::memcpy(&ver, base + l->version, 4);
        ver++;
        std::memcpy(base + l->version, &ver, 4);
    }
    return arr ? static_cast<T*>(managed::array_data(arr)) : nullptr;
}

// Replaces the list's contents with `n` elements copied from `src`.
template <class T>
void fill_list(Il2CppObject* list, const T* src, size_t n, const char* what) {
    T* dst = resize_list<T>(list, n, what);
    if (dst && n) std::memcpy(dst, src, n * sizeof(T));
}

}  // namespace radical::bindings
