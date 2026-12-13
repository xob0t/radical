// Managed field deserialization: a script's serialized fields, read from the bytes after a
// MonoBehaviour's native header (serialize::unity::MonoBehaviour::raw) into its managed object.
//
// Unity's rules, cut down to what players ship:
//   - fields of the class and its bases (base first), up to MonoBehaviour / ScriptableObject;
//   - public, or [SerializeField]; never static, const, readonly or [NonSerialized];
//   - types: primitives, string, enums (their underlying size), UnityEngine.Object references
//     (PPtr: int32 file id, int64 path id), [Serializable] structs and classes outside System,
//     T[] and List<T> of those, and UnityEngine's plain structs (Vector2/3/4, Quaternion,
//     Color, Color32, Rect, Bounds, LayerMask, Vector2Int/3Int, RectInt, BoundsInt);
//   - every field ends 4-aligned; array elements are packed, the array ends 4-aligned;
//   - other field types (System.Object, interfaces, delegates, Dictionary, nested arrays)
//     are not serialized and so not in the data.
// Types Unity serializes natively (AnimationCurve, Gradient, GUIStyle, RectOffset,
// Matrix4x4, Hash128, [SerializeReference]) are not read: reading stops there with a log
// line, and the fields after keep the values the constructor gave them.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "serialize/serialized_file.h"

struct Il2CppClass;
struct Il2CppObject;

namespace radical {
class Object;
}

namespace radical::assets {

struct FieldReadResult {
    bool complete = false;  // every field read and every byte consumed
    size_t consumed = 0;
    size_t fields = 0;      // top-level fields read
    std::string summary;    // "name=value; ..." of the top-level fields
    std::string error;      // why it stopped, if it did
};

// Identifies the object being deserialized in warnings/callbacks without forcing callers to
// format a string on the hot path.
struct FieldReadLabel {
    const std::string* full = nullptr;
    const char* class_name = nullptr;
    const char* file_name = nullptr;
    int64_t path_id = 0;

    std::string format() const;
};

// Flat open-addressed Object* -> Object* map used by Instantiate() to remap internal references
// without per-node heap allocations. Keys are non-null native Object pointers.
struct ObjectRemap {
    struct Slot {
        Object* key = nullptr;
        Object* value = nullptr;
    };
    std::vector<Slot> slots;
    size_t used = 0;
    // True when every key in the table is a GameObject or Component (the normal GameObject
    // Instantiate case): lets Cloner skip lookups for persistent assets (Sprites, Materials, ...).
    bool scene_objects_only = false;

    static size_t hash(const Object* p) {
        uint64_t x = uint64_t(reinterpret_cast<uintptr_t>(p)) >> 3;
        x *= 0x9E3779B97F4A7C15ull;
        return size_t(x ^ (x >> 29));
    }

    void reserve(size_t expected) {
        size_t cap = 16;
        while (cap * 7 < expected * 10) cap *= 2;
        if (cap > slots.size()) rehash(cap);
    }

    void rehash(size_t next_cap) {
        std::vector<Slot> grown(next_cap);
        const size_t mask = next_cap - 1;
        for (const Slot& s : slots) {
            if (!s.key) continue;
            size_t i = hash(s.key) & mask;
            while (grown[i].key) i = (i + 1) & mask;
            grown[i] = s;
        }
        slots.swap(grown);
    }

    void insert(Object* key, Object* value) {
        if (!key) return;
        if (slots.empty() || (used + 1) * 10 > slots.size() * 7)
            rehash(slots.empty() ? 16 : slots.size() * 2);
        const size_t mask = slots.size() - 1;
        size_t i = hash(key) & mask;
        while (slots[i].key) {
            if (slots[i].key == key) {
                slots[i].value = value;
                return;
            }
            i = (i + 1) & mask;
        }
        slots[i] = Slot{key, value};
        used++;
    }

    bool lookup(const Object* key, Object*& out) const {
        if (slots.empty() || !key) return false;
        const size_t mask = slots.size() - 1;
        for (size_t i = hash(key) & mask; slots[i].key; i = (i + 1) & mask) {
            if (slots[i].key == key) {
                out = slots[i].value;
                return true;
            }
        }
        return false;
    }

    Object* find_or_null(const Object* key) const {
        Object* out = nullptr;
        return lookup(key, out) ? out : nullptr;
    }
};

// Reads into `obj` (an instance of `klass`). `file` resolves the PPtrs. `what` / `label` names the
// object in log lines. When `build_summary` is false, per-field formatting into FieldReadResult::summary
// is skipped (errors and warnings are still reported).
FieldReadResult read_managed_fields(Il2CppObject* obj, Il2CppClass* klass, const uint8_t* data, size_t size,
                                    serialize::SerializedFile* file, const std::string& what,
                                    bool build_summary = true);
FieldReadResult read_managed_fields(Il2CppObject* obj, Il2CppClass* klass, const uint8_t* data, size_t size,
                                    serialize::SerializedFile* file, const FieldReadLabel& label,
                                    bool build_summary = true);

// Deep-copies Unity-serialized managed fields from `src` to `dst` (both instances of `klass`),
// remapping any UnityEngine.Object reference whose native Object* appears in `remap`.
void clone_managed_fields(Il2CppObject* src, Il2CppObject* dst, Il2CppClass* klass, const ObjectRemap& remap);
void clone_managed_fields(Il2CppObject* src, Il2CppObject* dst, Il2CppClass* klass,
                          const std::unordered_map<Object*, Object*>& remap);

// Walks Unity-serialized managed fields of `obj` (instance of `klass`) without invoking any managed callbacks,
// calling `visit(target, ctx)` for every live native UnityEngine.Object referenced.
void for_each_managed_object_ref(Il2CppObject* obj, Il2CppClass* klass, void (*visit)(Object*, void*), void* ctx);

// Reusable managed reference scanner for bulk reachability passes (UnloadUnusedAssets): shares an open-addressed
// visited table across all scanned objects (with per-pointer min-depth tracking so depth-limited cyclic graphs keep
// exact semantics), avoiding per-object hash allocations and repeated walks of shared [Serializable] graphs.
class ManagedRefScanSession {
public:
    ManagedRefScanSession();
    ~ManagedRefScanSession();
    ManagedRefScanSession(const ManagedRefScanSession&) = delete;
    ManagedRefScanSession& operator=(const ManagedRefScanSession&) = delete;

    void scan(Il2CppObject* obj, Il2CppClass* klass, void (*visit)(Object*, void*), void* ctx);
    // Flushes any buffered managed object references collected by scan() into `visit(target, ctx)`.
    // Call when the outer worklist drains so all buffered references are resolved and delivered.
    void flush(void (*visit)(Object*, void*), void* ctx);

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

// Test hook for RADICAL_UNLOAD_FAST_REF_SCAN: -1 env default, 0 off (legacy RefScanner), 1 on (RefScanPlan).
void set_fast_ref_scan_for_test(int mode);

// Collects every live native UnityEngine.Object* referenced by Unity-serialized fields of `obj`
// (an instance of `klass`), walking nested structs, [Serializable] classes, arrays, and List<T>s.
// Read-only: never invokes managed callbacks or mutates managed state.
void collect_managed_object_refs(Il2CppObject* obj, Il2CppClass* klass, std::vector<Object*>& out);

// Compare valid UTF-8 bytes against a managed UTF-16 buffer without copying into C-heap strings.
// Returns false on invalid UTF-8 or mismatch.
bool utf8_equals_utf16(const char* utf8, size_t utf8_len, const uint16_t* u16, int32_t u16_len);

// Scoped deduplication pool for serialized strings read by read_managed_fields() on the current
// thread (for example across a SceneLoadScope). Assumes managed code does not mutate System.String
// contents in place via unsafe/fixed pointers. Pooled strings are rooted in lazily allocated
// managed string[] chunks for the scope's lifetime and released on destruction so no permanent GC
// roots or C-heap tables remain after loading finishes.
class StringPoolScope {
public:
    StringPoolScope();
    ~StringPoolScope();
    StringPoolScope(const StringPoolScope&) = delete;
    StringPoolScope& operator=(const StringPoolScope&) = delete;

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

}  // namespace radical::assets
