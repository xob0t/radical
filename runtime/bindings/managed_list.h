// A managed System.Collections.Generic.List<T> (blittable structs or object references), read and written in place
// through its fields (_items, _size, _version), for icalls and native helpers that take the list object itself.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <unordered_map>

#include "core/log.h"
#include "core/mutex.h"
#include "core/profile.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"

namespace radical::bindings {

struct ListLayout {
    size_t items = 0, size = 0, version = 0;
    bool valid = false;
    bool has_version = false;
    Il2CppClass* elem = nullptr;
    int elem_size = 0;
};

namespace detail {

struct ListLayoutCacheSlot {
    Il2CppClass* klass = nullptr;
    const ListLayout* layout = nullptr;
};

struct ListLayoutCacheState {
    static constexpr size_t kMainSlots = 64;
    static constexpr size_t kMainMask = kMainSlots - 1;

    platform::Mutex mu;
    std::unordered_map<Il2CppClass*, ListLayout> map;
    // Accessed only on the main thread (or before set_main_thread()), storing pointers into `map`'s
    // node-stable entries so evictions never invalidate returned `const ListLayout*` pointers.
    ListLayoutCacheSlot main_slots[kMainSlots];

    static ListLayoutCacheState& get() {
        static ListLayoutCacheState state;
        return state;
    }

    const ListLayout* resolve_slow(Il2CppClass* k) {
        std::lock_guard<platform::Mutex> lock(mu);
        if (auto it = map.find(k); it != map.end()) return it->second.valid ? &it->second : nullptr;
        ListLayout l;
        FieldInfo* items = nullptr;
        FieldInfo* size = nullptr;
        FieldInfo* ver = nullptr;
        for (Il2CppClass* c = k; c;
             c = il2cpp::il2cpp_class_get_parent ? il2cpp::il2cpp_class_get_parent(c) : nullptr) {
            if (!items) items = il2cpp::il2cpp_class_get_field_from_name(c, "_items");
            if (!size) size = il2cpp::il2cpp_class_get_field_from_name(c, "_size");
            if (!ver) ver = il2cpp::il2cpp_class_get_field_from_name(c, "_version");
            if (items && size && ver) break;
        }
        if (items && size) {
            l.valid = true;
            l.items = il2cpp::il2cpp_field_get_offset(items);
            l.size = il2cpp::il2cpp_field_get_offset(size);
            if (ver) {
                l.has_version = true;
                l.version = il2cpp::il2cpp_field_get_offset(ver);
            }
            if (il2cpp::il2cpp_field_get_type && il2cpp::il2cpp_class_from_type &&
                il2cpp::il2cpp_class_get_element_class) {
                if (Il2CppClass* arr = il2cpp::il2cpp_class_from_type(il2cpp::il2cpp_field_get_type(items))) {
                    l.elem = il2cpp::il2cpp_class_get_element_class(arr);
                    l.elem_size = (l.elem && il2cpp::il2cpp_class_array_element_size)
                                      ? il2cpp::il2cpp_class_array_element_size(l.elem)
                                      : 0;
                }
            }
        }
        auto& stored = map[k] = l;
        return stored.valid ? &stored : nullptr;
    }
};

inline constexpr size_t kMaxListCount = size_t(std::numeric_limits<int32_t>::max());

inline size_t next_list_capacity(size_t current, size_t needed) {
    const size_t grown = current <= (kMaxListCount / 2) ? current * 2 : kMaxListCount;
    return std::min(kMaxListCount, std::max<size_t>({needed, grown, 4}));
}

inline void bump_list_version(uint8_t* base, const ListLayout* l) {
    if (!l->has_version) return;
    int32_t ver = 0;
    std::memcpy(&ver, base + l->version, sizeof ver);
    ver = static_cast<int32_t>(static_cast<uint32_t>(ver) + 1u);
    std::memcpy(base + l->version, &ver, sizeof ver);
}

// TEST-ONLY: clears cached ListLayout entries (when unit tests swap or reset fake IL2CPP metadata).
inline void reset_list_layout_cache_for_test() {
    auto& state = ListLayoutCacheState::get();
    std::lock_guard<platform::Mutex> lock(state.mu);
    state.map.clear();
    for (auto& s : state.main_slots) s = {};
}

}  // namespace detail

// The field offsets and element class of a List<T> class, or null when `k` isn't one.
// Lock-free direct-mapped cache on the main thread; mutex-guarded fallback off the main thread.
inline const ListLayout* list_layout(Il2CppClass* k) {
    if (!k) return nullptr;
    auto& state = detail::ListLayoutCacheState::get();
    if (!profile::main_thread_set() || profile::on_main()) {
        const uintptr_t h = reinterpret_cast<uintptr_t>(k);
        auto& slot = state.main_slots[((h >> 4) ^ (h >> 10)) & detail::ListLayoutCacheState::kMainMask];
        if (slot.klass == k) return slot.layout;
        const ListLayout* resolved = state.resolve_slow(k);
        slot.klass = k;
        slot.layout = resolved;
        return resolved;
    }
    return state.resolve_slow(k);
}

// The layout of `list` when it is a List<T> whose element is `elem_bytes` long, else null (once a warning per `what`).
inline const ListLayout* list_of(Il2CppObject* list, size_t elem_bytes, const char* what) {
    if (!list) return nullptr;
    const ListLayout* l = list_layout(il2cpp::il2cpp_object_get_class(list));
    if (!l || !l->elem || l->elem_size != int(elem_bytes)) {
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
    return count ? static_cast<const T*>(managed::array_data(arr)) : nullptr;
}

// Makes the list hold exactly `n` elements (its array grown geometrically when too small; the elements are left for
// the caller to write) and returns them, or null when it isn't such a list, `n == 0`, or allocation fails (leaving
// `_items` and `_size` untouched on OOM).
template <class T>
T* resize_list(Il2CppObject* list, size_t n, const char* what) {
    if (n > detail::kMaxListCount) return nullptr;
    const ListLayout* l = list_of(list, sizeof(T), what);
    if (!l) return nullptr;
    auto* base = reinterpret_cast<uint8_t*>(list);
    Il2CppArray* arr = *reinterpret_cast<Il2CppArray**>(base + l->items);
    if (n > 0 && (!arr || il2cpp::il2cpp_array_length(arr) < n)) {
        // Grown geometrically, as List<T> grows: a list refilled every frame (typewriter text, an animated mesh
        // effect) stops reallocating once it reaches its size.
        const size_t have = arr ? il2cpp::il2cpp_array_length(arr) : 0;
        Il2CppArray* fresh = il2cpp::il2cpp_array_new(l->elem, detail::next_list_capacity(have, n));
        if (!fresh) return nullptr;
        arr = fresh;
        managed::store_ref(list, base + l->items, reinterpret_cast<Il2CppObject*>(arr));
    }
    const int32_t count = int32_t(n);
    std::memcpy(base + l->size, &count, 4);
    detail::bump_list_version(base, l);
    return (n > 0 && arr) ? static_cast<T*>(managed::array_data(arr)) : nullptr;
}

// Replaces the list's contents with `n` elements copied from `src`.
template <class T>
void fill_list(Il2CppObject* list, const T* src, size_t n, const char* what) {
    T* dst = resize_list<T>(list, n, what);
    if (dst && n) std::memcpy(dst, src, n * sizeof(T));
}

// Zero-allocation read of a managed List<T> of reference types. Sets `count` to the clamped element count and returns
// the backing array's slots (entries may be null if managed code stored nulls), or null when empty/invalid.
inline Il2CppObject* const* read_ref_list(Il2CppObject* list, size_t& count) {
    count = 0;
    if (!list) return nullptr;
    const ListLayout* l = list_layout(il2cpp::il2cpp_object_get_class(list));
    if (!l) return nullptr;
    auto* base = reinterpret_cast<const uint8_t*>(list);
    int32_t n = 0;
    std::memcpy(&n, base + l->size, sizeof n);
    Il2CppArray* arr = *reinterpret_cast<Il2CppArray* const*>(base + l->items);
    if (n <= 0 || !arr) return nullptr;
    const size_t len = std::min<size_t>(size_t(n), il2cpp::il2cpp_array_length(arr));
    if (len == 0) return nullptr;
    auto* data = static_cast<Il2CppObject* const*>(managed::array_data(arr));
    if (!data) return nullptr;
    count = len;
    return data;
}

// Replaces a managed List<T> of reference types with `count` elements produced by `get(i)` (i in [0, count)).
// Grows geometrically on demand, clears trailing slots when shrinking, bumps `_version`, and leaves `_items`/`_size`
// untouched if `il2cpp_array_new` returns null (OOM). Returns the number of elements written, or 0 on failure.
template <class GetObj>
int32_t fill_ref_list_with(Il2CppObject* list, size_t count, Il2CppClass* fallback_elem, GetObj&& get) {
    if (!list || count > detail::kMaxListCount) return 0;
    const ListLayout* l = list_layout(il2cpp::il2cpp_object_get_class(list));
    if (!l) return 0;
    auto* base = reinterpret_cast<uint8_t*>(list);
    Il2CppArray* arr = *reinterpret_cast<Il2CppArray**>(base + l->items);
    int32_t old_size = 0;
    std::memcpy(&old_size, base + l->size, sizeof old_size);
    size_t arr_len = arr ? il2cpp::il2cpp_array_length(arr) : 0;
    if (count > 0 && (!arr || arr_len < count)) {
        Il2CppClass* elem = l->elem ? l->elem : fallback_elem;
        if (!elem) return 0;
        const size_t cap = detail::next_list_capacity(arr_len, count);
        Il2CppArray* fresh = il2cpp::il2cpp_array_new(elem, cap);
        if (!fresh) return 0;
        managed::store_ref(list, base + l->items, reinterpret_cast<Il2CppObject*>(fresh));
        arr = fresh;
        arr_len = cap;
        old_size = 0;
    }
    if (arr && (count > 0 || old_size > 0)) {
        auto* holder = reinterpret_cast<Il2CppObject*>(arr);
        auto** slots = static_cast<Il2CppObject**>(managed::array_data(arr));
        for (size_t i = 0; i < count; i++) managed::store_ref(holder, &slots[i], get(i));
        const size_t prev = old_size > 0 ? std::min<size_t>(size_t(old_size), arr_len) : 0;
        for (size_t i = count; i < prev; i++) managed::store_ref(holder, &slots[i], nullptr);
    }
    const int32_t n = int32_t(count);
    std::memcpy(base + l->size, &n, sizeof n);
    detail::bump_list_version(base, l);
    return n;
}

inline int32_t fill_ref_list(Il2CppObject* list, Il2CppObject* const* items, size_t count,
                             Il2CppClass* fallback_elem = nullptr) {
    return fill_ref_list_with(list, count, fallback_elem, [items](size_t i) -> Il2CppObject* { return items[i]; });
}

}  // namespace radical::bindings
