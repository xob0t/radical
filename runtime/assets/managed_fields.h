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

// Reads into `obj` (an instance of `klass`). `file` resolves the PPtrs. `what` names the
// object in log lines. When `build_summary` is false, per-field formatting into FieldReadResult::summary
// is skipped (errors and warnings are still reported).
FieldReadResult read_managed_fields(Il2CppObject* obj, Il2CppClass* klass, const uint8_t* data, size_t size,
                                    serialize::SerializedFile* file, const std::string& what,
                                    bool build_summary = true);

// Deep-copies Unity-serialized managed fields from `src` to `dst` (both instances of `klass`),
// remapping any UnityEngine.Object reference whose native Object* appears in `remap`.
void clone_managed_fields(Il2CppObject* src, Il2CppObject* dst, Il2CppClass* klass,
                          const std::unordered_map<Object*, Object*>& remap);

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
