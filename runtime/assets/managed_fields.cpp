#include "assets/managed_fields.h"

#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "assets/assets.h"
#include "core/animation_curve.h"
#include "core/env_switch.h"
#include "core/gradient.h"
#include "core/log.h"
#include "core/object.h"
#include "core/rect_offset.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"
#include "serialize/io.h"
#include "core/property_name.h"
#include "core/mutex.h"

namespace radical::assets {

namespace {

namespace ser = serialize;

constexpr int kMaxDepth = 10;  // Unity's serialization depth limit for nested classes

struct ClassPlan;

enum class Kind : uint8_t {
    Skip,            // not serialized by Unity: not in the data
    Primitive,       // size bytes, copied
    String,
    ObjectRef,       // PPtr
    PlainStruct,     // a UnityEngine struct whose serialized form is its managed layout
    Struct,          // [Serializable] user struct: its fields, recursively
    Class,           // [Serializable] user class: its fields, recursively
    Array,           // T[]
    List,            // List<T>
    RectOffset,      // UnityEngine.RectOffset (4 int32s: left, right, top, bottom)
    AnimationCurve,  // UnityEngine.AnimationCurve (vector<Keyframe> + pre/post infinity + rotationOrder)
    Gradient,        // UnityEngine.Gradient (8 ColorRGBA keys + 8 ctimes + 8 atimes + mode/colorSpace/counts)
    PropertyName,    // UnityEngine.PropertyName: serialized as a string, held as its int id (core/property_name.h)
    Unsupported,     // serialized by Unity, but not by us: stop
};

struct TypeInfo {
    Kind kind = Kind::Skip;
    Il2CppClass* klass = nullptr;        // the field's class (array/list: the container)
    int size = 0;                        // Primitive / PlainStruct: bytes; Primitive bool: 1
    bool is_bool = false;
    bool is_valuetype = false;
    Il2CppClass* elem = nullptr;         // Array / List: element class
    const TypeInfo* elem_info = nullptr; // Array / List: cached pre-classified element TypeInfo
    int elem_stride = 0;                 // Array / List: il2cpp_class_array_element_size(elem)
    const ClassPlan* sub_plan = nullptr; // Struct / Class: cached ClassPlan for klass
    size_t field_off0 = 0;               // List: _items; RectOffset/AnimationCurve: m_Ptr
    size_t field_off1 = 0;               // List: _size; RectOffset: m_SourceStyle; AnimationCurve: m_RequiresNativeCleanup
    bool has_field0 = false;
    bool has_field1 = false;
    std::string why;                     // Unsupported: what
};

struct FieldPlan {
    FieldInfo* field;
    const char* name;
    size_t offset;
    TypeInfo type;
    bool reference;  // [SerializeReference]
};

struct DirectRefSlot {
    uint32_t offset = 0;
    uint8_t struct_depth = 0;  // number of enclosing value-type structs (0 for direct field)
};

struct ComplexRefSlot {
    enum class Op : uint8_t {
        Class = 0,
        ArrayObjRef = 1,
        ArrayStruct = 2,
        ArrayClass = 3,
        ListObjRef = 4,
        ListStruct = 5,
        ListClass = 6,
    };
    uint32_t offset = 0;
    Op op = Op::Class;
    uint8_t struct_depth = 0;
    uint8_t target_sealed = 0;
    uint8_t target_has_static_refs = 0;
    uint32_t elem_stride = 0;
    uint32_t list_items_off = 0;
    uint32_t list_size_off = 0;
    Il2CppClass* declared_class = nullptr;
    const ClassPlan* sub_plan = nullptr;
};

struct RefScanPlan {
    bool built = false;
    bool has_any = false;
    // True when entering an instance of this class does not need a visited-set insertion: either it has no nested
    // complex fields (leaf ObjectRef class) or it is a single-field acyclic chain wrapper (e.g. UnityEvent ->
    // PersistentCallGroup -> List<PersistentCall>) whose reachable subgraph is sealed and cycle-free.
    bool skip_visited = false;
    uint8_t max_direct_depth = 0;
    std::vector<DirectRefSlot> direct_refs;
    std::vector<ComplexRefSlot> complex_refs;
};

struct ClassPlan {
    std::vector<FieldPlan> fields;
    mutable RefScanPlan ref_scan;
    std::string full_name;
    std::string ctor_what;
    std::string before_serialize_what;
    std::string after_deserialize_what;
    const MethodInfo* default_ctor = nullptr;
    const MethodInfo* before_serialize = nullptr;
    const MethodInfo* after_deserialize = nullptr;
    bool is_unity_object = false;
};

struct Globals {
    bool ready = false;
    bool ui_toolkit_present = false;
    Il2CppClass* serialize_field = nullptr;
    Il2CppClass* serialize_reference = nullptr;
    Il2CppClass* scriptable_object = nullptr;
    Il2CppClass* serialization_callback_receiver = nullptr;
    Il2CppClass* string_class = nullptr;
    Il2CppString* empty_string = nullptr;
    Il2CppGCHandle empty_string_handle = nullptr;
    uint32_t object_header = 16;
};
Globals g;

void init_globals() {
    if (g.ready || !il2cpp::il2cpp_domain_get || !il2cpp::il2cpp_domain_get()) return;
    g.ready = true;
    g.ui_toolkit_present = managed::find_image("UnityEngine.UIElementsModule.dll") != nullptr ||
                           managed::find_image("UnityEngine.UIElementsModule") != nullptr;
    g.serialize_field = managed::find_class("UnityEngine", "SerializeField");
    g.serialize_reference = managed::find_class("UnityEngine", "SerializeReference");
    g.scriptable_object = managed::find_class("UnityEngine", "ScriptableObject");
    g.serialization_callback_receiver = managed::find_class("UnityEngine", "ISerializationCallbackReceiver");
    g.string_class = managed::find_class("System", "String");
    if (il2cpp::il2cpp_string_new_len) {
        g.empty_string = il2cpp::il2cpp_string_new_len("", 0);
        if (g.empty_string && il2cpp::il2cpp_gchandle_new) {
            g.empty_string_handle =
                il2cpp::il2cpp_gchandle_new(reinterpret_cast<Il2CppObject*>(g.empty_string), false);
        }
    }
    if (Il2CppClass* obj = managed::find_class("System", "Object"))
        g.object_header = uint32_t(il2cpp::il2cpp_class_instance_size(obj));
    if (!g.serialize_field) RWARN("fields", "UnityEngine.SerializeField not in this build: only public fields are read");
}

// Shared immutable 0-length T[] singletons (equivalent to List<T>.s_emptyArray), rooted via GCHandle.
// Used ONLY for List<T>._items when resetting a list to empty (array fields and Instantiate array clones
// always allocate a fresh T[0] so reference identity and covariant GetType() match Unity).
Il2CppArray* empty_array_of(Il2CppClass* elem) {
    if (!elem || !il2cpp::il2cpp_array_new) return nullptr;
    if (!il2cpp::il2cpp_gchandle_new) return il2cpp::il2cpp_array_new(elem, 0);
    static platform::Mutex mu;
    static std::unordered_map<Il2CppClass*, Il2CppArray*> cache;
    static std::vector<Il2CppGCHandle> handles;
    {
        std::lock_guard<platform::Mutex> lock(mu);
        auto it = cache.find(elem);
        if (it != cache.end()) return it->second;
    }
    Il2CppArray* arr = il2cpp::il2cpp_array_new(elem, 0);
    if (!arr) return nullptr;
    Il2CppGCHandle h = il2cpp::il2cpp_gchandle_new(reinterpret_cast<Il2CppObject*>(arr), false);
    if (!h) return arr;
    std::lock_guard<platform::Mutex> lock(mu);
    auto [it, inserted] = cache.emplace(elem, arr);
    if (inserted) {
        handles.push_back(h);
        return arr;
    }
    if (il2cpp::il2cpp_gchandle_free) il2cpp::il2cpp_gchandle_free(h);
    return it->second;
}

uint64_t hash_utf8(const char* data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= static_cast<unsigned char>(data[i]);
        h *= 1099511628211ULL;
    }
    return h ? h : 1;  // 0 marks an empty hash slot
}

// Compare valid UTF-8 bytes against a managed UTF-16 buffer without copying into C-heap strings.
// Returns false on invalid UTF-8 or mismatch.
}  // namespace

bool utf8_equals_utf16(const char* utf8, size_t utf8_len, const uint16_t* u16, int32_t u16_len) {
    if (u16_len < 0) return false;
    const size_t n16 = size_t(u16_len);
    size_t i = 0;
    size_t j = 0;
    while (i < utf8_len && j < n16) {
        const unsigned char b = static_cast<unsigned char>(utf8[i]);
        if (b >= 0x80) break;
        if (u16[j] != uint16_t(b)) return false;
        i++;
        j++;
    }
    while (i < utf8_len) {
        const unsigned char b0 = static_cast<unsigned char>(utf8[i]);
        uint32_t cp = 0;
        if (b0 < 0x80) {
            cp = b0;
            i += 1;
        } else if ((b0 & 0xE0) == 0xC0) {
            if (i + 1 >= utf8_len) return false;
            const unsigned char b1 = static_cast<unsigned char>(utf8[i + 1]);
            if ((b1 & 0xC0) != 0x80) return false;
            cp = (uint32_t(b0 & 0x1F) << 6) | uint32_t(b1 & 0x3F);
            if (cp < 0x80) return false;
            i += 2;
        } else if ((b0 & 0xF0) == 0xE0) {
            if (i + 2 >= utf8_len) return false;
            const unsigned char b1 = static_cast<unsigned char>(utf8[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(utf8[i + 2]);
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) return false;
            cp = (uint32_t(b0 & 0x0F) << 12) | (uint32_t(b1 & 0x3F) << 6) | uint32_t(b2 & 0x3F);
            if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
            i += 3;
        } else if ((b0 & 0xF8) == 0xF0) {
            if (i + 3 >= utf8_len) return false;
            const unsigned char b1 = static_cast<unsigned char>(utf8[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(utf8[i + 2]);
            const unsigned char b3 = static_cast<unsigned char>(utf8[i + 3]);
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) return false;
            cp = (uint32_t(b0 & 0x07) << 18) | (uint32_t(b1 & 0x3F) << 12) | (uint32_t(b2 & 0x3F) << 6) |
                 uint32_t(b3 & 0x3F);
            if (cp < 0x10000 || cp > 0x10FFFF) return false;
            i += 4;
        } else {
            return false;
        }
        if (cp <= 0xFFFF) {
            if (j >= n16 || u16[j++] != uint16_t(cp)) return false;
        } else {
            cp -= 0x10000;
            if (j + 1 >= n16) return false;
            if (u16[j++] != uint16_t(0xD800 | (cp >> 10))) return false;
            if (u16[j++] != uint16_t(0xDC00 | (cp & 0x3FF))) return false;
        }
    }
    return j == n16;
}

namespace {

// Scoped open-addressed string interning table for scene loads.
// Keys are 64-bit hashes checked directly against the rooted managed UTF-16 buffers, avoiding
// C-heap std::string copies during scene loads. Assumes managed code does not mutate System.String
// contents in place via unsafe/fixed pointers.
struct ScopedStringPool {
    struct Slot {
        uint64_t hash = 0;
        Il2CppString* str = nullptr;
    };

    static constexpr size_t kChunkSize = 256;
    static constexpr size_t kInitialCapacity = 256;
    static constexpr size_t kMaxEntries = 16384;

    std::vector<Slot> table;
    size_t count = 0;
    std::vector<Il2CppGCHandle> chunk_handles;
    Il2CppArray* cur_chunk = nullptr;
    size_t cur_pos = 0;

    ~ScopedStringPool() {
        if (il2cpp::il2cpp_gchandle_free) {
            for (Il2CppGCHandle h : chunk_handles) il2cpp::il2cpp_gchandle_free(h);
        }
    }

    void rehash(size_t new_cap) {
        std::vector<Slot> next(new_cap);
        const size_t mask = new_cap - 1;
        for (const Slot& s : table) {
            if (!s.hash) continue;
            size_t idx = size_t(s.hash) & mask;
            while (next[idx].hash) idx = (idx + 1) & mask;
            next[idx] = s;
        }
        table = std::move(next);
    }

    Il2CppString* intern(const char* data, size_t len) {
        if (!il2cpp::il2cpp_string_chars || !il2cpp::il2cpp_string_length)
            return il2cpp::il2cpp_string_new_len(data, uint32_t(len));
        const uint64_t h = hash_utf8(data, len);
        if (!table.empty()) {
            const size_t mask = table.size() - 1;
            size_t idx = size_t(h) & mask;
            while (table[idx].hash) {
                if (table[idx].hash == h) {
                    Il2CppString* cand = table[idx].str;
                    if (utf8_equals_utf16(data, len, reinterpret_cast<const uint16_t*>(il2cpp::il2cpp_string_chars(cand)),
                                          il2cpp::il2cpp_string_length(cand))) {
                        return cand;
                    }
                }
                idx = (idx + 1) & mask;
            }
        }
        Il2CppString* str = il2cpp::il2cpp_string_new_len(data, uint32_t(len));
        if (!str || count >= kMaxEntries || !g.string_class || !il2cpp::il2cpp_array_new ||
            !il2cpp::il2cpp_gchandle_new || !il2cpp::il2cpp_gchandle_free) {
            return str;
        }
        // Only pool strings that round-trip cleanly (skips malformed UTF-8 sequences).
        if (!utf8_equals_utf16(data, len, reinterpret_cast<const uint16_t*>(il2cpp::il2cpp_string_chars(str)),
                               il2cpp::il2cpp_string_length(str)))
            return str;
        if (!cur_chunk || cur_pos >= kChunkSize) {
            Il2CppArray* next = il2cpp::il2cpp_array_new(g.string_class, kChunkSize);
            if (!next) return str;
            Il2CppGCHandle gh = il2cpp::il2cpp_gchandle_new(reinterpret_cast<Il2CppObject*>(next), false);
            if (!gh) return str;
            chunk_handles.push_back(gh);
            cur_chunk = next;
            cur_pos = 0;
        }
        auto** elems = static_cast<Il2CppObject**>(managed::array_data(cur_chunk));
        managed::store_ref(reinterpret_cast<Il2CppObject*>(cur_chunk), &elems[cur_pos],
                           reinterpret_cast<Il2CppObject*>(str));
        cur_pos++;
        if (table.empty()) {
            table.resize(kInitialCapacity);
        } else if ((count + 1) * 10 >= table.size() * 7) {
            rehash(table.size() * 2);
        }
        const size_t mask = table.size() - 1;
        size_t idx = size_t(h) & mask;
        while (table[idx].hash) idx = (idx + 1) & mask;
        table[idx] = {h, str};
        count++;
        return str;
    }
};

thread_local ScopedStringPool* t_string_pool = nullptr;

Il2CppString* make_serialized_string(const char* data, size_t len) {
    if (len == 0) {
        if (g.empty_string) return g.empty_string;
        return il2cpp::il2cpp_string_new_len("", 0);
    }
    if (t_string_pool) return t_string_pool->intern(data, len);
    return il2cpp::il2cpp_string_new_len(data, uint32_t(len));
}

const ClassPlan& plan_of(Il2CppClass* klass);
const TypeInfo* element_type_of(Il2CppClass* elem);

FieldInfo* find_field_hier(Il2CppClass* klass, const char* name) {
    for (Il2CppClass* k = klass; k; k = il2cpp::il2cpp_class_get_parent(k))
        if (FieldInfo* f = il2cpp::il2cpp_class_get_field_from_name(k, name)) return f;
    return nullptr;
}

int32_t serialized_infinity_to_wrap_mode(int32_t inf) {
    // Serialized AnimationCurve m_PreInfinity / m_PostInfinity: 0 Loop, 1 PingPong, 2 ClampForever.
    if (inf == 0) return 2;  // WrapMode.Loop
    if (inf == 1) return 4;  // WrapMode.PingPong
    return 8;                // WrapMode.ClampForever
}

bool is_system_class(Il2CppClass* k) {
    const char* image = il2cpp::il2cpp_image_get_name(il2cpp::il2cpp_class_get_image(k));
    if (!image) return false;
    return std::strcmp(image, "mscorlib.dll") == 0 || std::strcmp(image, "netstandard.dll") == 0 ||
           std::strncmp(image, "System.", 7) == 0 || std::strcmp(image, "System.dll") == 0;
}

bool in_unity_engine(Il2CppClass* k) {
    const char* ns = il2cpp::il2cpp_class_get_namespace(k);
    return ns && std::strcmp(ns, "UnityEngine") == 0;
}

// UnityEngine structs whose serialized fields are exactly their managed fields, in order.
int plain_struct_size(const char* name) {
    struct P { const char* name; int size; };
    static const P table[] = {{"Vector2", 8},   {"Vector3", 12},    {"Vector4", 16},  {"Quaternion", 16},
                              {"Color", 16},    {"Color32", 4},     {"Rect", 16},     {"Bounds", 24},
                              {"LayerMask", 4}, {"Vector2Int", 8},  {"Vector3Int", 12}, {"RectInt", 16},
                              {"BoundsInt", 24}, {"Matrix4x4", 64}, {"Hash128", 16}};
    for (const P& p : table)
        if (std::strcmp(p.name, name) == 0) return p.size;
    return 0;
}

// UnityEngine types with native serialization we don't reproduce.
bool natively_serialized(Il2CppClass* k) {
    static const char* names[] = {"GUIStyle", "SphericalHarmonicsL2", "LazyLoadReference`1", "GUIContent"};
    const char* n = il2cpp::il2cpp_class_get_name(k);
    for (const char* s : names)
        if (std::strcmp(s, n) == 0) return true;
    return false;
}

bool gradient_has_color_space(const ser::SerializedFile* file) {
    if (!file) return true;  // default to Unity 2022.2+ / 6000.x layout
    const std::string& v = file->unity_version();
    int major = 0, minor = 0;
    if (std::sscanf(v.c_str(), "%d.%d", &major, &minor) < 2) return true;
    return major > 2022 || (major == 2022 && minor >= 2);
}

int primitive_size(int t, bool* is_bool) {
    *is_bool = t == IL2CPP_TYPE_BOOLEAN;
    switch (t) {
        case IL2CPP_TYPE_BOOLEAN: case IL2CPP_TYPE_I1: case IL2CPP_TYPE_U1: return 1;
        case IL2CPP_TYPE_CHAR: case IL2CPP_TYPE_I2: case IL2CPP_TYPE_U2: return 2;
        case IL2CPP_TYPE_I4: case IL2CPP_TYPE_U4: case IL2CPP_TYPE_R4: return 4;
        case IL2CPP_TYPE_I8: case IL2CPP_TYPE_U8: case IL2CPP_TYPE_R8: return 8;
        default: return 0;
    }
}

bool is_list(Il2CppClass* k) {
    return std::strcmp(il2cpp::il2cpp_class_get_name(k), "List`1") == 0 &&
           std::strcmp(il2cpp::il2cpp_class_get_namespace(k), "System.Collections.Generic") == 0;
}

Il2CppClass* list_element(Il2CppClass* list) {
    FieldInfo* items = il2cpp::il2cpp_class_get_field_from_name(list, "_items");
    if (!items) return nullptr;
    Il2CppClass* arr = il2cpp::il2cpp_class_from_type(il2cpp::il2cpp_field_get_type(items));
    return arr ? il2cpp::il2cpp_class_get_element_class(arr) : nullptr;
}

TypeInfo classify(const Il2CppType* type, bool as_element);

// BCL types Unity's serializer writes: the primitives, string and List<T>. A field of one of these
// that reaches unresolved_type has lost its metadata (a placeholder class where the primitive should
// be), not a type Unity leaves out.
bool unity_serialized_bcl_type(const char* ns, const char* name) {
    if (std::strcmp(ns, "System") == 0) {
        static const char* names[] = {"Boolean", "Char",   "SByte",  "Byte",   "Int16",  "UInt16", "Int32",
                                      "UInt32",  "Int64",  "UInt64", "Single", "Double", "String"};
        for (const char* n : names)
            if (std::strcmp(n, name) == 0) return true;
        return false;
    }
    // List<T> is "List`1" with metadata, but dn2cpp names a metadata-less instantiation "List_<arg>".
    return std::strcmp(ns, "System.Collections.Generic") == 0 &&
           (std::strncmp(name, "List`1", 6) == 0 ||
            (std::strncmp(name, "List_", 5) == 0 && std::strncmp(name, "List_Enumerator_", 16) != 0));
}

// A field type with no class metadata in this build (an AOT backend left it out). Unity may write
// anything from zero bytes to a nested struct for it, so reading on would desync every later field:
// stop instead. The exception is a CoreLib/BCL type Unity never serializes (DateTime, Dictionary,
// delegates ...): it isn't in the field plan at all. A primitive, string or List<T> is serialized,
// so it stops the read like any other unresolved type.
TypeInfo unresolved_type(Il2CppClass* k, TypeInfo ti) {
    Il2CppClass* outer = k;
    while (Il2CppClass* decl = il2cpp::il2cpp_class_get_declaring_type(outer)) outer = decl;
    const char* ns = il2cpp::il2cpp_class_get_namespace(outer);
    const char* n = il2cpp::il2cpp_class_get_name(k);
    bool serialized = outer == k && ns && n && unity_serialized_bcl_type(ns, n);
    if (!serialized && ns &&
        (std::strcmp(ns, "System") == 0 || std::strncmp(ns, "System.", 7) == 0 ||
         std::strcmp(ns, "Microsoft") == 0 || std::strncmp(ns, "Microsoft.", 10) == 0 ||
         std::strncmp(ns, "Internal", 8) == 0 || std::strncmp(ns, "Dn2Cpp", 6) == 0))
        return ti;
    // When dn2cpp strips unused UI Toolkit (no UnityEngine.UIElementsModule image in the build),
    // UnityEngine.UI interop fields such as EventSystem.m_UIToolkitInterop become unresolved
    // placeholders; skip them quietly instead of stopping and logging an error.
    if (!g.ui_toolkit_present && ns &&
        (std::strcmp(ns, "UnityEngine.UIElements") == 0 ||
         std::strncmp(ns, "UnityEngine.UIElements.", 23) == 0))
        return ti;
    std::string name = managed::class_full_name(k);
    ti.kind = Kind::Unsupported;
    ti.why = name + " (no class metadata in this build: its serialized size is unknown)";
    RERROR_ONCE_KEY("fields", name.c_str(),
                    "serialized field type %s has no class metadata in this build; objects with such a field "
                    "stop reading there",
                    name.c_str());
    return ti;
}

TypeInfo classify_class(Il2CppClass* k, bool as_element) {
    TypeInfo ti;
    ti.klass = k;
    const Il2CppType* type = il2cpp::il2cpp_class_get_type(k);
    int t = il2cpp::il2cpp_type_get_type(type);
    bool valuetype = il2cpp::il2cpp_class_is_valuetype(k);
    ti.is_valuetype = valuetype;
    if (int ps = primitive_size(t, &ti.is_bool)) {
        ti.kind = Kind::Primitive;
        ti.size = ps;
        return ti;
    }
    if (t == IL2CPP_TYPE_STRING) {
        ti.kind = Kind::String;
        return ti;
    }
    if (valuetype && il2cpp::il2cpp_class_is_enum(k)) {
        const Il2CppType* base = il2cpp::il2cpp_class_enum_basetype(k);
        int bt = base ? il2cpp::il2cpp_type_get_type(base) : IL2CPP_TYPE_I4;
        ti.size = primitive_size(bt, &ti.is_bool);
        ti.is_bool = false;
        ti.kind = ti.size ? Kind::Primitive : Kind::Unsupported;
        if (!ti.size) ti.why = "enum " + managed::class_full_name(k) + " with an unusual base type";
        return ti;
    }
    if (t == IL2CPP_TYPE_SZARRAY) {
        if (as_element) return ti;  // arrays of arrays are not serialized
        Il2CppClass* e = il2cpp::il2cpp_class_get_element_class(k);
        const TypeInfo* et = element_type_of(e);
        if (et->kind == Kind::Skip) return ti;
        if (et->kind == Kind::Unsupported) return *et;
        ti.kind = Kind::Array;
        ti.elem = e;
        ti.elem_info = et;
        ti.elem_stride = et->elem_stride;
        return ti;
    }
    if (t == IL2CPP_TYPE_ARRAY) return ti;  // multi-dimensional arrays are not serialized
    if (t == IL2CPP_TYPE_GENERICINST && is_list(k)) {
        if (as_element) return ti;
        Il2CppClass* e = list_element(k);
        if (!e) {
            ti.kind = Kind::Unsupported;
            ti.why = managed::class_full_name(k) + " without _items";
            return ti;
        }
        const TypeInfo* et = element_type_of(e);
        if (et->kind == Kind::Skip) return ti;
        if (et->kind == Kind::Unsupported) return *et;
        ti.kind = Kind::List;
        ti.elem = e;
        ti.elem_info = et;
        ti.elem_stride = et->elem_stride;
        if (FieldInfo* items = il2cpp::il2cpp_class_get_field_from_name(k, "_items")) {
            ti.field_off0 = il2cpp::il2cpp_field_get_offset(items);
            ti.has_field0 = true;
        }
        if (FieldInfo* sz = il2cpp::il2cpp_class_get_field_from_name(k, "_size")) {
            ti.field_off1 = il2cpp::il2cpp_field_get_offset(sz);
            ti.has_field1 = true;
        }
        return ti;
    }
    if (!il2cpp::il2cpp_class_get_image(k)) return unresolved_type(k, ti);
    if (!valuetype && managed::is_subclass(k, managed::classes.object)) {
        ti.kind = Kind::ObjectRef;
        return ti;
    }
    if (in_unity_engine(k)) {
        const char* n = il2cpp::il2cpp_class_get_name(k);
        if (valuetype) {
            if (int s = plain_struct_size(n)) {
                uint32_t align = 0;
                if (il2cpp::il2cpp_class_value_size(k, &align) == s) {
                    ti.kind = Kind::PlainStruct;
                    ti.size = s;
                    return ti;
                }
            }
        }
        if (std::strcmp(n, "RectOffset") == 0) {
            ti.kind = Kind::RectOffset;
            if (FieldInfo* f = find_field_hier(k, "m_Ptr")) {
                ti.field_off0 = il2cpp::il2cpp_field_get_offset(f);
                ti.has_field0 = true;
            }
            if (FieldInfo* f = find_field_hier(k, "m_SourceStyle")) {
                ti.field_off1 = il2cpp::il2cpp_field_get_offset(f);
                ti.has_field1 = true;
            }
            return ti;
        }
        if (std::strcmp(n, "AnimationCurve") == 0) {
            ti.kind = Kind::AnimationCurve;
            if (FieldInfo* f = find_field_hier(k, "m_Ptr")) {
                ti.field_off0 = il2cpp::il2cpp_field_get_offset(f);
                ti.has_field0 = true;
            }
            if (FieldInfo* f = find_field_hier(k, "m_RequiresNativeCleanup")) {
                ti.field_off1 = il2cpp::il2cpp_field_get_offset(f);
                ti.has_field1 = true;
            }
            return ti;
        }
        if (std::strcmp(n, "Gradient") == 0) {
            ti.kind = Kind::Gradient;
            if (FieldInfo* f = find_field_hier(k, "m_Ptr")) {
                ti.field_off0 = il2cpp::il2cpp_field_get_offset(f);
                ti.has_field0 = true;
            }
            if (FieldInfo* f = find_field_hier(k, "m_RequiresNativeCleanup")) {
                ti.field_off1 = il2cpp::il2cpp_field_get_offset(f);
                ti.has_field1 = true;
            }
            return ti;
        }
        if (valuetype && std::strcmp(n, "PropertyName") == 0) {
            ti.kind = Kind::PropertyName;
            ti.size = 4;
            return ti;
        }
        // ExposedReference<T>: its exposedName (a PropertyName) and defaultValue (an object), as its fields.
        if (valuetype && std::strcmp(n, "ExposedReference`1") == 0) {
            ti.kind = Kind::Struct;
            return ti;
        }
        if (natively_serialized(k)) {
            ti.kind = Kind::Unsupported;
            ti.why = managed::class_full_name(k) + " (serialized natively by Unity)";
            return ti;
        }
    }
    if (is_system_class(k)) return ti;  // DateTime, Dictionary, Nullable, delegates, System.Object ...
    int flags = il2cpp::il2cpp_class_get_flags(k);
    if (!(flags & kTypeSerializable)) return ti;
    if (flags & 0x20 /* TYPE_ATTRIBUTE_INTERFACE */) return ti;
    if (!valuetype && il2cpp::il2cpp_class_is_abstract(k)) return ti;
    ti.kind = valuetype ? Kind::Struct : Kind::Class;
    return ti;
}

const TypeInfo* element_type_of(Il2CppClass* elem) {
    static std::unordered_map<Il2CppClass*, std::unique_ptr<TypeInfo>> cache;
    auto it = cache.find(elem);
    if (it != cache.end()) return it->second.get();
    auto entry = std::make_unique<TypeInfo>();
    TypeInfo* raw = entry.get();
    // Insert before resolving sub_plan so cyclic element types (e.g. class Node { List<Node> children; })
    // observe the already-classified Kind rather than recursing infinitely.
    cache.emplace(elem, std::move(entry));
    *raw = classify_class(elem, true);
    raw->elem_stride = il2cpp::il2cpp_class_array_element_size(elem);
    if (raw->kind == Kind::Struct || raw->kind == Kind::Class) raw->sub_plan = &plan_of(elem);
    return raw;
}

TypeInfo classify(const Il2CppType* type, bool as_element) {
    int t = il2cpp::il2cpp_type_get_type(type);
    if (t == IL2CPP_TYPE_OBJECT || t == IL2CPP_TYPE_I || t == IL2CPP_TYPE_U || t == IL2CPP_TYPE_PTR ||
        t == IL2CPP_TYPE_FNPTR || t == IL2CPP_TYPE_VAR || t == IL2CPP_TYPE_MVAR)
        return TypeInfo{};
    Il2CppClass* k = il2cpp::il2cpp_class_from_type(type);
    if (!k) return TypeInfo{};
    TypeInfo ti = classify_class(k, as_element);
    if (ti.kind == Kind::Struct || ti.kind == Kind::Class) ti.sub_plan = &plan_of(k);
    return ti;
}

// Serialized fields, constructor and serialization callbacks of a class, bases first; cached.
const ClassPlan& plan_of(Il2CppClass* klass) {
    struct FastSlot {
        Il2CppClass* klass = nullptr;
        const ClassPlan* plan = nullptr;
    };
    constexpr size_t kFastCap = 512;
    static FastSlot fast[kFastCap];
    const size_t fidx = ((uintptr_t(klass) >> 4) ^ (uintptr_t(klass) >> 13)) & (kFastCap - 1);
    if (klass && fast[fidx].klass == klass) return *fast[fidx].plan;

    static std::unordered_map<Il2CppClass*, std::unique_ptr<ClassPlan>> cache;
    auto it = cache.find(klass);
    if (it != cache.end()) {
        // Note: on cyclic re-entry `plan` is populated in place before the outer `plan_of()` returns.
        if (klass) fast[fidx] = {klass, it->second.get()};
        return *it->second;
    }

    auto owned = std::make_unique<ClassPlan>();
    ClassPlan* plan = owned.get();
    plan->full_name = managed::class_full_name(klass);
    plan->default_ctor = il2cpp::il2cpp_class_get_method_from_name(klass, ".ctor", 0);
    if (plan->default_ctor) plan->ctor_what = plan->full_name + "..ctor";
    plan->is_unity_object = managed::classes.object && managed::is_subclass(klass, managed::classes.object);
    if (g.serialization_callback_receiver && managed::is_subclass(klass, g.serialization_callback_receiver)) {
        for (Il2CppClass* k = klass; k && !plan->before_serialize; k = il2cpp::il2cpp_class_get_parent(k)) {
            plan->before_serialize = il2cpp::il2cpp_class_get_method_from_name(
                k, "UnityEngine.ISerializationCallbackReceiver.OnBeforeSerialize", 0);
            if (!plan->before_serialize)
                plan->before_serialize = il2cpp::il2cpp_class_get_method_from_name(k, "OnBeforeSerialize", 0);
        }
        for (Il2CppClass* k = klass; k && !plan->after_deserialize; k = il2cpp::il2cpp_class_get_parent(k)) {
            plan->after_deserialize = il2cpp::il2cpp_class_get_method_from_name(
                k, "UnityEngine.ISerializationCallbackReceiver.OnAfterDeserialize", 0);
            if (!plan->after_deserialize)
                plan->after_deserialize = il2cpp::il2cpp_class_get_method_from_name(k, "OnAfterDeserialize", 0);
        }
        if (plan->before_serialize)
            plan->before_serialize_what = "Instantiate." + plan->full_name + ".OnBeforeSerialize";
        if (plan->after_deserialize)
            plan->after_deserialize_what = "Instantiate." + plan->full_name + ".OnAfterDeserialize";
    }
    // Insert before populating fields so self-referential [Serializable] classes resolve sub_plan without recursing.
    cache.emplace(klass, std::move(owned));

    std::vector<Il2CppClass*> chain;
    for (Il2CppClass* k = klass; k; k = il2cpp::il2cpp_class_get_parent(k)) {
        if (k == managed::classes.mono_behaviour || k == g.scriptable_object || k == managed::classes.object) break;
        const char* ns = il2cpp::il2cpp_class_get_namespace(k);
        const char* n = il2cpp::il2cpp_class_get_name(k);
        if (std::strcmp(ns, "System") == 0 && (std::strcmp(n, "Object") == 0 || std::strcmp(n, "ValueType") == 0)) break;
        chain.insert(chain.begin(), k);
    }
    std::vector<FieldPlan> fields;
    for (Il2CppClass* k : chain) {
        void* iter = nullptr;
        while (FieldInfo* f = il2cpp::il2cpp_class_get_fields(k, &iter)) {
            int flags = il2cpp::il2cpp_field_get_flags(f);
            if (flags & (kFieldStatic | kFieldLiteral | kFieldInitOnly | kFieldNotSerialized)) continue;
            bool reference = g.serialize_reference && il2cpp::il2cpp_field_has_attribute(f, g.serialize_reference);
            bool visible = (flags & kFieldAccessMask) == kFieldPublic ||
                           (g.serialize_field && il2cpp::il2cpp_field_has_attribute(f, g.serialize_field)) || reference;
            if (!visible) continue;
            FieldPlan p{f, il2cpp::il2cpp_field_get_name(f), il2cpp::il2cpp_field_get_offset(f), {}, reference};
            if (reference) {
                p.type.kind = Kind::Unsupported;
                p.type.why = "[SerializeReference]";
            } else {
                p.type = classify(il2cpp::il2cpp_field_get_type(f), false);
            }
            if (p.type.kind != Kind::Skip) fields.push_back(std::move(p));
        }
    }
    plan->fields = std::move(fields);
    fast[fidx] = {klass, plan};
    return *plan;
}

class Reader {
public:
    Reader(const uint8_t* data, size_t size, ser::SerializedFile* file, const FieldReadLabel& label, bool build_summary)
        : r_(data, size), file_(file), label_(label), build_summary_(build_summary) {}

    ser::ByteReader& r() { return r_; }
    std::string error;
    std::string summary;
    size_t top_fields = 0;

    // Reads the fields of `plan` into memory where field offsets are relative to `base`
    // (an object, or an unboxed struct minus the object header). `holder` owns the memory, for
    // write barriers.
    bool read_fields(const ClassPlan& plan, uint8_t* base, Il2CppObject* holder, int depth) {
        for (const FieldPlan& f : plan.fields) {
            push_path({f.name, -1});
            std::string value;
            std::string* text_out = (depth == 0 && build_summary_) ? &value : nullptr;
            bool ok = read_value(f.type, base + f.offset, holder, depth, text_out);
            if (!ok) {
                pop_path();
                return false;
            }
            r_.align(4);
            if (!r_.ok()) {
                bool res = fail("ran past the end of the data");
                pop_path();
                return res;
            }
            if (depth == 0) {
                top_fields++;
                if (build_summary_) {
                    if (!summary.empty()) summary += "; ";
                    summary += f.name;
                    summary += "=";
                    summary += value;
                }
            }
            pop_path();
        }
        return true;
    }

private:
    struct PathSeg {
        const char* field = nullptr;
        int32_t index = -1;
    };

    static constexpr size_t kInlinePathCap = 64;

    void push_path(PathSeg seg) {
        if (path_depth_ < kInlinePathCap) path_stack_[path_depth_] = seg;
        path_depth_++;
    }

    void pop_path() {
        if (path_depth_ > 0) path_depth_--;
    }

    std::string format_path() const {
        std::string out;
        const size_t n = path_depth_ < kInlinePathCap ? path_depth_ : kInlinePathCap;
        for (size_t i = 0; i < n; i++) {
            const PathSeg& seg = path_stack_[i];
            if (seg.field) {
                if (!out.empty()) out += '.';
                out += seg.field;
            } else {
                out += '[';
                out += std::to_string(seg.index);
                out += ']';
            }
        }
        return out;
    }

    const char* current_field_name() const {
        const size_t n = path_depth_ < kInlinePathCap ? path_depth_ : kInlinePathCap;
        for (size_t i = n; i > 0; --i) {
            if (path_stack_[i - 1].field) return path_stack_[i - 1].field;
        }
        return "";
    }

    bool fail(const std::string& why, const char* suffix = nullptr) {
        if (error.empty()) {
            char at[64];
            std::snprintf(at, sizeof at, " (at byte %llu of %llu)", (unsigned long long)r_.pos(), (unsigned long long)r_.size());
            error = format_path() + (suffix ? suffix : "") + ": " + why + at;
        }
        return false;
    }

    // Reads one value of type ti into `slot` (the field or element storage).
    bool read_value(const TypeInfo& ti, uint8_t* slot, Il2CppObject* holder, int depth, std::string* text) {
        switch (ti.kind) {
            case Kind::Skip:
                return true;
            case Kind::Unsupported:
                return fail("unsupported type " + (ti.why.empty() ? managed::class_full_name(ti.klass) : ti.why));
            case Kind::Primitive: {
                if (!r_.bytes(slot, size_t(ti.size))) return fail("ran past the end of the data");
                if (ti.is_bool) slot[0] = slot[0] ? 1 : 0;
                if (text) *text = describe_primitive(ti, slot);
                return true;
            }
            case Kind::String: {
                const char* sdata = nullptr;
                uint32_t slen = 0;
                if (!r_.aligned_string_view(sdata, slen)) return fail("bad string");
                Il2CppString* str = make_serialized_string(sdata, slen);
                managed::store_ref(holder, slot, reinterpret_cast<Il2CppObject*>(str));
                if (text) {
                    text->clear();
                    text->reserve(size_t(slen) + 2);
                    text->push_back('"');
                    text->append(sdata, slen);
                    text->push_back('"');
                }
                return true;
            }
            case Kind::ObjectRef: {
                ser::unity::PPtr p;
                p.file_id = r_.i32();
                p.path_id = r_.i64();
                if (!r_.ok()) return fail("ran past the end of the data");
                Il2CppObject* value = nullptr;
                if (!p.null()) {
                    Object* o = find_loaded(file_, p.file_id, p.path_id);
                    if (o) {
                        touch_loaded(o);
                    } else if (!text &&
                               defer_object_ref(file_, holder, slot, ti.klass, p, label_.class_name, label_.file_name,
                                                label_.path_id, current_field_name())) {
                        managed::store_ref(holder, slot, nullptr);
                        return true;
                    } else {
                        o = load(file_, p);
                    }
                    value = managed(o);
                    if (value) {
                        Il2CppClass* vk = il2cpp::il2cpp_object_get_class(value);
                        if (vk != ti.klass && !managed::is_subclass(vk, ti.klass)) {
                            std::string fpath = format_path();
                            std::string what = label_.format();
                            RWARN("fields", "%s.%s: PPtr (%d, %lld) is a %s, not a %s: left null", what.c_str(),
                                  fpath.c_str(), p.file_id, (long long)p.path_id,
                                  managed::class_full_name(vk).c_str(),
                                  managed::class_full_name(ti.klass).c_str());
                            value = nullptr;
                        }
                    }
                }
                // Cancel any earlier pending deferred write to this (holder, slot) so aliased fields
                // written with null or an already-loaded reference preserve last-write-wins semantics.
                cancel_deferred_object_ref(file_, holder, slot);
                managed::store_ref(holder, slot, value);
                if (text) {
                    char buf[96];
                    std::snprintf(buf, sizeof buf, "PPtr(%d,%lld)%s", p.file_id, (long long)p.path_id,
                                  p.null() ? " null" : value ? "" : " unresolved");
                    *text = buf;
                }
                return true;
            }
            case Kind::PlainStruct: {
                if (!r_.bytes(slot, size_t(ti.size))) return fail("ran past the end of the data");
                if (text) *text = managed::class_full_name(ti.klass) + "{...}";
                return true;
            }
            case Kind::PropertyName: {
                const char* sdata = nullptr;
                uint32_t slen = 0;
                if (!r_.aligned_string_view(sdata, slen)) return fail("bad PropertyName string");
                const int32_t id = serialized_property_name_id(std::string_view(sdata, slen));
                std::memcpy(slot, &id, sizeof id);
                if (text) {
                    text->assign("PropertyName(");
                    text->append(sdata, slen);
                    text->push_back(')');
                }
                return true;
            }
            case Kind::Struct: {
                if (depth >= kMaxDepth) return true;
                const ClassPlan& sub = ti.sub_plan ? *ti.sub_plan : plan_of(ti.klass);
                if (text) *text = sub.full_name + "{...}";
                return read_fields(sub, slot - g.object_header, holder, depth + 1);
            }
            case Kind::Class: {
                if (depth >= kMaxDepth) return true;
                const ClassPlan& sub = ti.sub_plan ? *ti.sub_plan : plan_of(ti.klass);
                Il2CppObject* obj = *reinterpret_cast<Il2CppObject**>(slot);
                if (!obj) obj = construct(ti.klass, sub);
                if (!obj) return fail("cannot create " + sub.full_name);
                managed::store_ref(holder, slot, obj);
                if (text) *text = sub.full_name + "{...}";
                if (!read_fields(sub, reinterpret_cast<uint8_t*>(obj), obj, depth + 1)) return false;
                if (sub.after_deserialize) {
                    std::string what = label_.format() + "." + format_path() + ".OnAfterDeserialize";
                    if (!defer_after_deserialize(file_, obj, sub.after_deserialize, what))
                        managed::invoke(sub.after_deserialize, obj, nullptr, what.c_str());
                }
                return true;
            }
            case Kind::RectOffset: {
                int32_t vals[4] = {};
                if (!r_.bytes(vals, sizeof vals)) return fail("ran past the end of RectOffset");
                Il2CppObject* ro = *reinterpret_cast<Il2CppObject**>(slot);
                if (!ro) ro = il2cpp::il2cpp_object_new(ti.klass);
                if (!ro) return fail("cannot create UnityEngine.RectOffset");
                if (ti.has_field0) {
                    auto* rb = reinterpret_cast<uint8_t*>(ro);
                    size_t ptr_off = ti.field_off0;
                    intptr_t ptr = 0;
                    std::memcpy(&ptr, rb + ptr_off, sizeof ptr);
                    NativeRectOffset* n = rect_offset_from_ptr(ptr);
                    if (n) {
                        n->left = vals[0];
                        n->right = vals[1];
                        n->top = vals[2];
                        n->bottom = vals[3];
                    } else {
                        intptr_t np = create_rect_offset(vals[0], vals[1], vals[2], vals[3]);
                        std::memcpy(rb + ptr_off, &np, sizeof np);
                    }
                    if (ti.has_field1) managed::store_ref(ro, rb + ti.field_off1, nullptr);
                }
                managed::store_ref(holder, slot, ro);
                if (text) *text = "RectOffset{" + std::to_string(vals[0]) + "," + std::to_string(vals[1]) + "," +
                                  std::to_string(vals[2]) + "," + std::to_string(vals[3]) + "}";
                return true;
            }
            case Kind::AnimationCurve: {
                int32_t count = r_.i32();
                if (!r_.ok() || count < 0 || count > (1 << 20))
                    return fail("bad AnimationCurve key count " + std::to_string(count));
                // Unity 2018+ Keyframe: time, value, inSlope, outSlope (4 floats), weightedMode (int32),
                // inWeight, outWeight (2 floats) = 28 bytes per keyframe.
                const size_t key_bytes = size_t(count) * sizeof(NativeKeyframe);
                if (r_.pos() + key_bytes + 12u > r_.size())
                    return fail("ran past the end of AnimationCurve");
                std::vector<NativeKeyframe> keys(static_cast<size_t>(count));
                if (count > 0 && !r_.bytes(keys.data(), key_bytes))
                    return fail("ran past the end of AnimationCurve");
                const int32_t pre_inf = r_.i32();
                const int32_t post_inf = r_.i32();
                const int32_t rot_order = r_.i32();
                if (!r_.ok()) return fail("ran past the end of AnimationCurve");
                const int32_t pre_wrap = serialized_infinity_to_wrap_mode(pre_inf);
                const int32_t post_wrap = serialized_infinity_to_wrap_mode(post_inf);

                Il2CppObject* curve = *reinterpret_cast<Il2CppObject**>(slot);
                if (!curve) curve = il2cpp::il2cpp_object_new(ti.klass);
                if (!curve) return fail("cannot create UnityEngine.AnimationCurve");
                if (ti.has_field0) {
                    auto* cb = reinterpret_cast<uint8_t*>(curve);
                    size_t ptr_off = ti.field_off0;
                    intptr_t ptr = 0;
                    std::memcpy(&ptr, cb + ptr_off, sizeof ptr);
                    if (std::shared_ptr<NativeAnimationCurve> held = acquire_animation_curve(ptr)) {
                        NativeAnimationCurve* nc = held.get();
                        std::lock_guard<NativeAnimationCurve::Mutex> lock(nc->mutex);
                        nc->keys = std::move(keys);
                        nc->pre_wrap_mode = pre_wrap;
                        nc->post_wrap_mode = post_wrap;
                        nc->rotation_order = rot_order;
                    } else {
                        intptr_t np =
                            create_animation_curve(keys.data(), keys.size(), pre_wrap, post_wrap, rot_order);
                        std::memcpy(cb + ptr_off, &np, sizeof np);
                        if (ti.has_field1) {
                            uint8_t one = 1;
                            std::memcpy(cb + ti.field_off1, &one, 1);
                        }
                    }
                }
                managed::store_ref(holder, slot, curve);
                if (text) *text = "AnimationCurve[" + std::to_string(count) + "]";
                return true;
            }
            case Kind::Gradient: {
                Color keys[8]{};
                uint16_t ctimes[8]{};
                uint16_t atimes[8]{};
                if (!r_.bytes(keys, sizeof keys) || !r_.bytes(ctimes, sizeof ctimes) || !r_.bytes(atimes, sizeof atimes))
                    return fail("ran past the end of Gradient");
                NativeGradient ng;
                if (gradient_has_color_space(file_)) {
                    uint8_t tail[4]{};
                    if (!r_.bytes(tail, sizeof tail)) return fail("ran past the end of Gradient");
                    ng.mode = int32_t(tail[0]);
                    ng.color_space = int32_t(static_cast<int8_t>(tail[1]));
                    ng.color_count = uint8_t(std::clamp<int>(tail[2], 1, 8));
                    ng.alpha_count = uint8_t(std::clamp<int>(tail[3], 1, 8));
                } else {
                    int32_t mode = r_.i32();
                    uint8_t counts[2]{};
                    if (!r_.ok() || !r_.bytes(counts, sizeof counts)) return fail("ran past the end of Gradient");
                    r_.align(4);
                    ng.mode = mode;
                    ng.color_space = -1;
                    ng.color_count = uint8_t(std::clamp<int>(counts[0], 1, 8));
                    ng.alpha_count = uint8_t(std::clamp<int>(counts[1], 1, 8));
                }
                for (int i = 0; i < 8; i++) {
                    ng.colors[i] = {keys[i].r, keys[i].g, keys[i].b, 1.0f};
                    ng.alphas[i] = keys[i].a;
                    ng.color_times[i] = float(ctimes[i]) / 65535.0f;
                    ng.alpha_times[i] = float(atimes[i]) / 65535.0f;
                }

                Il2CppObject* grad = *reinterpret_cast<Il2CppObject**>(slot);
                if (!grad) grad = il2cpp::il2cpp_object_new(ti.klass);
                if (!grad) return fail("cannot create UnityEngine.Gradient");
                if (ti.has_field0) {
                    auto* gb = reinterpret_cast<uint8_t*>(grad);
                    intptr_t ptr = 0;
                    std::memcpy(&ptr, gb + ti.field_off0, sizeof ptr);
                    if (!update_gradient(ptr, ng)) {
                        intptr_t np = create_gradient(ng);
                        std::memcpy(gb + ti.field_off0, &np, sizeof np);
                        if (ti.has_field1) {
                            uint8_t one = 1;
                            std::memcpy(gb + ti.field_off1, &one, 1);
                        }
                    }
                }
                managed::store_ref(holder, slot, grad);
                if (text) *text = "Gradient[" + std::to_string(ng.color_count) + "c," +
                                  std::to_string(ng.alpha_count) + "a]";
                return true;
            }
            case Kind::Array:
            case Kind::List: {
                int32_t count = r_.i32();
                // Every serialized element takes at least a byte, except structs without
                // serialized fields; the cap only guards the allocation against bad data.
                if (!r_.ok() || count < 0 || count > (1 << 24))
                    return fail("bad element count " + std::to_string(count));
                if (ti.kind == Kind::Array) {
                    // Always allocate a fresh T[0] for array fields so reference identity and covariant GetType()
                    // (e.g. a Base[] field initialized to new Derived[0] in .ctor) match Unity.
                    Il2CppArray* arr = il2cpp::il2cpp_array_new(ti.elem, uintptr_t(count));
                    const SceneDeferMark defer_mark = deferred_scene_mark(file_);
                    if (count > 0 && !read_elements(ti, arr, count, depth)) {
                        rollback_deferred_scene(file_, defer_mark);
                        return false;
                    }
                    r_.align(4);
                    managed::store_ref(holder, slot, reinterpret_cast<Il2CppObject*>(arr));
                } else {
                    if (!ti.has_field0 || !ti.has_field1) return fail("List<T> without _items/_size");
                    if (count == 0) {
                        Il2CppObject* list = *reinterpret_cast<Il2CppObject**>(slot);
                        if (!list) {
                            list = il2cpp::il2cpp_object_new(ti.klass);
                            if (!list) return fail("cannot create " + managed::class_full_name(ti.klass));
                            uint8_t* lb = reinterpret_cast<uint8_t*>(list);
                            Il2CppArray* arr = empty_array_of(ti.elem);
                            managed::store_ref(list, lb + ti.field_off0, reinterpret_cast<Il2CppObject*>(arr));
                            std::memcpy(lb + ti.field_off1, &count, sizeof count);
                        } else {
                            uint8_t* lb = reinterpret_cast<uint8_t*>(list);
                            Il2CppArray* existing_arr = *reinterpret_cast<Il2CppArray**>(lb + ti.field_off0);
                            int32_t existing_size = 0;
                            std::memcpy(&existing_size, lb + ti.field_off1, sizeof existing_size);
                            // List<T>.ctor() initializes _items = s_emptyArray (length 0) and _size = 0.
                            // Skip replacing _items when the list is already in that state.
                            if (!existing_arr || existing_size != 0 || il2cpp::il2cpp_array_length(existing_arr) != 0) {
                                Il2CppArray* arr = empty_array_of(ti.elem);
                                managed::store_ref(list, lb + ti.field_off0, reinterpret_cast<Il2CppObject*>(arr));
                                std::memcpy(lb + ti.field_off1, &count, sizeof count);
                            }
                        }
                        r_.align(4);
                        managed::store_ref(holder, slot, list);
                    } else {
                        Il2CppArray* arr = il2cpp::il2cpp_array_new(ti.elem, uintptr_t(count));
                        const SceneDeferMark defer_mark = deferred_scene_mark(file_);
                        if (!read_elements(ti, arr, count, depth)) {
                            rollback_deferred_scene(file_, defer_mark);
                            return false;
                        }
                        r_.align(4);
                        Il2CppObject* list = *reinterpret_cast<Il2CppObject**>(slot);
                        if (!list) list = il2cpp::il2cpp_object_new(ti.klass);
                        if (!list) {
                            rollback_deferred_scene(file_, defer_mark);
                            return fail("cannot create " + managed::class_full_name(ti.klass));
                        }
                        uint8_t* lb = reinterpret_cast<uint8_t*>(list);
                        managed::store_ref(list, lb + ti.field_off0, reinterpret_cast<Il2CppObject*>(arr));
                        std::memcpy(lb + ti.field_off1, &count, sizeof count);
                        managed::store_ref(holder, slot, list);
                    }
                }
                if (text)
                    *text = managed::class_full_name(ti.elem) + (ti.kind == Kind::Array ? "[" : " List[") +
                            std::to_string(count) + "]";
                return true;
            }
        }
        return true;
    }

    bool read_elements(const TypeInfo& container, Il2CppArray* arr, int32_t count, int depth) {
        const TypeInfo& et = *container.elem_info;
        uint8_t* data = static_cast<uint8_t*>(managed::array_data(arr));
        int stride = container.elem_stride;
        Il2CppObject* holder = reinterpret_cast<Il2CppObject*>(arr);
        if (et.kind == Kind::Primitive || et.kind == Kind::PlainStruct) {
            size_t bytes = size_t(count) * size_t(et.size);
            if (stride != et.size) return fail("element size mismatch");
            if (!r_.bytes(data, bytes)) return fail("ran past the end of the data", "[]");
            if (et.is_bool)
                for (int32_t i = 0; i < count; i++) data[i] = data[i] ? 1 : 0;
            return true;
        }
        for (int32_t i = 0; i < count; i++) {
            push_path({nullptr, i});
            bool ok = read_value(et, data + size_t(i) * size_t(stride), holder, depth, nullptr);
            pop_path();
            if (!ok) return false;
        }
        return true;
    }

    Il2CppObject* construct(Il2CppClass* k, const ClassPlan& plan) {
        Il2CppObject* obj = il2cpp::il2cpp_object_new(k);
        if (!obj) return nullptr;
        if (plan.default_ctor) managed::invoke(plan.default_ctor, obj, nullptr, plan.ctor_what.c_str());
        return obj;
    }

    static std::string describe_primitive(const TypeInfo& ti, const uint8_t* b) {
        char buf[64];
        int t = il2cpp::il2cpp_type_get_type(il2cpp::il2cpp_class_get_type(ti.klass));
        if (il2cpp::il2cpp_class_is_enum(ti.klass)) t = -1;
        int64_t iv = 0;
        std::memcpy(&iv, b, size_t(ti.size));
        if (ti.size < 8 && t != IL2CPP_TYPE_U1 && t != IL2CPP_TYPE_U2 && t != IL2CPP_TYPE_U4 && t != IL2CPP_TYPE_CHAR &&
            t != IL2CPP_TYPE_BOOLEAN) {
            int shift = 64 - 8 * ti.size;
            iv = (iv << shift) >> shift;  // sign-extend
        }
        if (t == IL2CPP_TYPE_R4) {
            float f;
            std::memcpy(&f, b, 4);
            std::snprintf(buf, sizeof buf, "%.9g", f);
        } else if (t == IL2CPP_TYPE_R8) {
            double d;
            std::memcpy(&d, b, 8);
            std::snprintf(buf, sizeof buf, "%.17g", d);
        } else if (t == IL2CPP_TYPE_BOOLEAN) {
            return b[0] ? "true" : "false";
        } else {
            std::snprintf(buf, sizeof buf, "%lld", (long long)iv);
        }
        return buf;
    }

    ser::ByteReader r_;
    ser::SerializedFile* file_;
    const FieldReadLabel& label_;
    bool build_summary_ = true;
    PathSeg path_stack_[kInlinePathCap];
    size_t path_depth_ = 0;
};

}  // namespace

std::string FieldReadLabel::format() const {
    if (full) return *full;
    std::string out = class_name ? class_name : "<unknown>";
    if (file_name) {
        out += " (";
        out += file_name;
        out += " path id ";
        out += std::to_string(path_id);
        out += ")";
    }
    return out;
}

FieldReadResult read_managed_fields(Il2CppObject* obj, Il2CppClass* klass, const uint8_t* data, size_t size,
                                    ser::SerializedFile* file, const FieldReadLabel& label, bool build_summary) {
    init_globals();
    const ClassPlan& plan = plan_of(klass);
    FieldReadResult res;
    Reader rd(data, size, file, label, build_summary);
    bool ok = rd.read_fields(plan, reinterpret_cast<uint8_t*>(obj), obj, 0);
    res.consumed = rd.r().pos();
    res.fields = rd.top_fields;
    res.summary = std::move(rd.summary);
    if (!ok) {
        res.error = rd.error;
        std::string what = label.format();
        RWARN("fields", "%s: stopped: %s; later fields keep their constructor values", what.c_str(), res.error.c_str());
    } else if (res.consumed != size) {
        res.error = "read " + std::to_string(res.consumed) + " of " + std::to_string(size) +
                    " bytes: the field rules and the data disagree";
        std::string what = label.format();
        RWARN("fields", "%s: %s", what.c_str(), res.error.c_str());
    } else {
        res.complete = true;
    }
    if (plan.after_deserialize) {
        std::string what = label.format() + ".OnAfterDeserialize";
        if (!defer_after_deserialize(file, obj, plan.after_deserialize, what))
            managed::invoke(plan.after_deserialize, obj, nullptr, what.c_str());
    }
    return res;
}

FieldReadResult read_managed_fields(Il2CppObject* obj, Il2CppClass* klass, const uint8_t* data, size_t size,
                                    ser::SerializedFile* file, const std::string& what, bool build_summary) {
    FieldReadLabel label;
    label.full = &what;
    return read_managed_fields(obj, klass, data, size, file, label, build_summary);
}

namespace {

class Cloner {
public:
    explicit Cloner(const ObjectRemap& remap) : remap_(remap) {}

    void clone_fields(const ClassPlan& plan, uint8_t* src_base, uint8_t* dst_base, Il2CppObject* dst_holder, int depth) {
        for (const FieldPlan& f : plan.fields) {
            clone_value(f.type, src_base + f.offset, dst_base + f.offset, dst_holder, depth);
        }
    }

private:
    void clone_value(const TypeInfo& ti, uint8_t* src_slot, uint8_t* dst_slot, Il2CppObject* dst_holder, int depth) {
        switch (ti.kind) {
            case Kind::Skip:
                return;
            case Kind::Primitive:
            case Kind::PlainStruct:
            case Kind::PropertyName:
                std::memcpy(dst_slot, src_slot, size_t(ti.size));
                return;
            case Kind::String: {
                Il2CppObject* s = *reinterpret_cast<Il2CppObject**>(src_slot);
                managed::store_ref(dst_holder, dst_slot, s);
                return;
            }
            case Kind::ObjectRef: {
                Il2CppObject* ref = *reinterpret_cast<Il2CppObject**>(src_slot);
                if (ref && !remap_.slots.empty()) {
                    if (Object* nat = object_from_ptr(managed::cached_ptr(ref))) {
                        if (!remap_.scene_objects_only || nat->class_id == ClassID::GameObject || nat->is_component()) {
                            Object* mapped = nullptr;
                            if (remap_.lookup(nat, mapped))
                                ref = (mapped && !mapped->is_destroyed()) ? managed::wrapper_of(mapped) : nullptr;
                        }
                    }
                }
                managed::store_ref(dst_holder, dst_slot, ref);
                return;
            }
            case Kind::Struct: {
                if (depth >= kMaxDepth) return;
                const ClassPlan& sub = ti.sub_plan ? *ti.sub_plan : plan_of(ti.klass);
                clone_fields(sub, src_slot - g.object_header, dst_slot - g.object_header, dst_holder, depth + 1);
                return;
            }
            case Kind::Class: {
                if (depth >= kMaxDepth) return;
                Il2CppObject* src_obj = *reinterpret_cast<Il2CppObject**>(src_slot);
                if (!src_obj) {
                    managed::store_ref(dst_holder, dst_slot, nullptr);
                    return;
                }
                Il2CppClass* ck = il2cpp::il2cpp_object_get_class(src_obj);
                const ClassPlan& sub = (ck == ti.klass && ti.sub_plan) ? *ti.sub_plan : plan_of(ck);
                if (sub.before_serialize)
                    managed::invoke(sub.before_serialize, src_obj, nullptr, sub.before_serialize_what.c_str());
                Il2CppObject* dst_obj = il2cpp::il2cpp_object_new(ck);
                if (!dst_obj) return;
                if (sub.default_ctor) managed::invoke(sub.default_ctor, dst_obj, nullptr, sub.ctor_what.c_str());
                managed::store_ref(dst_holder, dst_slot, dst_obj);
                clone_fields(sub, reinterpret_cast<uint8_t*>(src_obj), reinterpret_cast<uint8_t*>(dst_obj), dst_obj,
                             depth + 1);
                if (sub.after_deserialize)
                    managed::invoke(sub.after_deserialize, dst_obj, nullptr, sub.after_deserialize_what.c_str());
                return;
            }
            case Kind::Array: {
                Il2CppArray* src_arr = *reinterpret_cast<Il2CppArray**>(src_slot);
                if (!src_arr) {
                    managed::store_ref(dst_holder, dst_slot, nullptr);
                    return;
                }
                uintptr_t len = il2cpp::il2cpp_array_length(src_arr);
                Il2CppArray* dst_arr = il2cpp::il2cpp_array_new(ti.elem, len);
                if (!dst_arr) return;
                if (len > 0) clone_elements(ti, src_arr, dst_arr, len, depth);
                managed::store_ref(dst_holder, dst_slot, reinterpret_cast<Il2CppObject*>(dst_arr));
                return;
            }
            case Kind::List: {
                Il2CppObject* src_list = *reinterpret_cast<Il2CppObject**>(src_slot);
                if (!src_list) {
                    managed::store_ref(dst_holder, dst_slot, nullptr);
                    return;
                }
                if (!ti.has_field0 || !ti.has_field1) return;
                uint8_t* sb = reinterpret_cast<uint8_t*>(src_list);
                Il2CppArray* src_arr = *reinterpret_cast<Il2CppArray**>(sb + ti.field_off0);
                int32_t count = 0;
                std::memcpy(&count, sb + ti.field_off1, sizeof count);
                if (count < 0) count = 0;
                Il2CppObject* dst_list = il2cpp::il2cpp_object_new(ti.klass);
                if (!dst_list) return;
                uint8_t* db = reinterpret_cast<uint8_t*>(dst_list);
                if (count == 0) {
                    Il2CppArray* dst_arr = empty_array_of(ti.elem);
                    managed::store_ref(dst_list, db + ti.field_off0, reinterpret_cast<Il2CppObject*>(dst_arr));
                    std::memcpy(db + ti.field_off1, &count, sizeof count);
                } else {
                    Il2CppArray* dst_arr = il2cpp::il2cpp_array_new(ti.elem, uintptr_t(count));
                    if (src_arr && dst_arr) {
                        uintptr_t src_len = il2cpp::il2cpp_array_length(src_arr);
                        uintptr_t n = uintptr_t(count) < src_len ? uintptr_t(count) : src_len;
                        clone_elements(ti, src_arr, dst_arr, n, depth);
                    }
                    managed::store_ref(dst_list, db + ti.field_off0, reinterpret_cast<Il2CppObject*>(dst_arr));
                    std::memcpy(db + ti.field_off1, &count, sizeof count);
                }
                managed::store_ref(dst_holder, dst_slot, dst_list);
                return;
            }
            case Kind::RectOffset: {
                Il2CppObject* src_ro = *reinterpret_cast<Il2CppObject**>(src_slot);
                if (!src_ro) {
                    managed::store_ref(dst_holder, dst_slot, nullptr);
                    return;
                }
                Il2CppObject* dst_ro = il2cpp::il2cpp_object_new(ti.klass);
                if (!dst_ro) return;
                if (ti.has_field0) {
                    size_t ptr_off = ti.field_off0;
                    intptr_t sp = 0;
                    std::memcpy(&sp, reinterpret_cast<const uint8_t*>(src_ro) + ptr_off, sizeof sp);
                    NativeRectOffset* sn = rect_offset_from_ptr(sp);
                    intptr_t dp =
                        sn ? create_rect_offset(sn->left, sn->right, sn->top, sn->bottom) : create_rect_offset();
                    std::memcpy(reinterpret_cast<uint8_t*>(dst_ro) + ptr_off, &dp, sizeof dp);
                }
                managed::store_ref(dst_holder, dst_slot, dst_ro);
                return;
            }
            case Kind::AnimationCurve: {
                Il2CppObject* src_c = *reinterpret_cast<Il2CppObject**>(src_slot);
                if (!src_c) {
                    managed::store_ref(dst_holder, dst_slot, nullptr);
                    return;
                }
                Il2CppObject* dst_c = il2cpp::il2cpp_object_new(ti.klass);
                if (!dst_c) return;
                if (ti.has_field0) {
                    size_t ptr_off = ti.field_off0;
                    intptr_t sp = 0;
                    std::memcpy(&sp, reinterpret_cast<const uint8_t*>(src_c) + ptr_off, sizeof sp);
                    intptr_t dp = 0;
                    if (auto sn = acquire_animation_curve(sp)) {
                        std::lock_guard<NativeAnimationCurve::Mutex> lock(sn->mutex);
                        dp = create_animation_curve(sn->keys.data(), sn->keys.size(), sn->pre_wrap_mode,
                                                    sn->post_wrap_mode, sn->rotation_order);
                    } else {
                        dp = create_animation_curve();
                    }
                    auto* db = reinterpret_cast<uint8_t*>(dst_c);
                    std::memcpy(db + ptr_off, &dp, sizeof dp);
                    if (ti.has_field1) {
                        uint8_t one = 1;
                        std::memcpy(db + ti.field_off1, &one, 1);
                    }
                }
                managed::store_ref(dst_holder, dst_slot, dst_c);
                return;
            }
            case Kind::Gradient: {
                Il2CppObject* src_g = *reinterpret_cast<Il2CppObject**>(src_slot);
                if (!src_g) {
                    managed::store_ref(dst_holder, dst_slot, nullptr);
                    return;
                }
                Il2CppObject* dst_g = il2cpp::il2cpp_object_new(ti.klass);
                if (!dst_g) return;
                if (ti.has_field0) {
                    intptr_t sp = 0;
                    std::memcpy(&sp, reinterpret_cast<const uint8_t*>(src_g) + ti.field_off0, sizeof sp);
                    NativeGradient copy;
                    intptr_t dp = copy_gradient(sp, copy) ? create_gradient(copy) : create_gradient();
                    auto* db = reinterpret_cast<uint8_t*>(dst_g);
                    std::memcpy(db + ti.field_off0, &dp, sizeof dp);
                    if (ti.has_field1) {
                        uint8_t one = 1;
                        std::memcpy(db + ti.field_off1, &one, 1);
                    }
                }
                managed::store_ref(dst_holder, dst_slot, dst_g);
                return;
            }
            case Kind::Unsupported: {
                if (ti.klass && !ti.is_valuetype) {
                    Il2CppObject* s = *reinterpret_cast<Il2CppObject**>(src_slot);
                    if (s) managed::store_ref(dst_holder, dst_slot, s);
                }
                return;
            }
        }
    }

    void clone_elements(const TypeInfo& container, Il2CppArray* src_arr, Il2CppArray* dst_arr, uintptr_t count,
                        int depth) {
        const TypeInfo& et = *container.elem_info;
        auto* sdata = static_cast<uint8_t*>(managed::array_data(src_arr));
        auto* ddata = static_cast<uint8_t*>(managed::array_data(dst_arr));
        int stride = container.elem_stride;
        if (et.kind == Kind::Primitive || et.kind == Kind::PlainStruct) {
            if (stride == et.size) std::memcpy(ddata, sdata, size_t(count) * size_t(stride));
            return;
        }
        auto* holder = reinterpret_cast<Il2CppObject*>(dst_arr);
        for (uintptr_t i = 0; i < count; i++) {
            clone_value(et, sdata + size_t(i) * size_t(stride), ddata + size_t(i) * size_t(stride), holder, depth);
        }
    }

    const ObjectRemap& remap_;
};

class RefScanner {
public:
    RefScanner(void (*visit)(Object*, void*), void* ctx) : visit_(visit), ctx_(ctx) {}

    void scan_fields(const ClassPlan& plan, const uint8_t* base, int depth) {
        for (const FieldPlan& f : plan.fields) {
            if (f.type.kind == Kind::Skip || f.type.kind == Kind::Primitive || f.type.kind == Kind::PlainStruct ||
                f.type.kind == Kind::PropertyName || f.type.kind == Kind::String || f.type.kind == Kind::RectOffset ||
                f.type.kind == Kind::AnimationCurve || f.type.kind == Kind::Gradient || f.type.kind == Kind::Unsupported)
                continue;
            scan_value(f.type, base + f.offset, depth);
        }
    }

private:
    void scan_value(const TypeInfo& ti, const uint8_t* slot, int depth) {
        switch (ti.kind) {
            case Kind::Skip:
            case Kind::Primitive:
            case Kind::PlainStruct:
            case Kind::PropertyName:
            case Kind::String:
            case Kind::RectOffset:
            case Kind::AnimationCurve:
            case Kind::Gradient:
            case Kind::Unsupported:
                return;
            case Kind::ObjectRef: {
                Il2CppObject* ref = *reinterpret_cast<Il2CppObject* const*>(slot);
                if (!ref) return;
                if (Object* nat = object_from_ptr(managed::cached_ptr(ref))) {
                    if (!nat->is_destroyed()) visit_(nat, ctx_);
                }
                return;
            }
            case Kind::Struct: {
                if (depth >= kMaxDepth) return;
                const ClassPlan& sub = ti.sub_plan ? *ti.sub_plan : plan_of(ti.klass);
                scan_fields(sub, slot - g.object_header, depth + 1);
                return;
            }
            case Kind::Class: {
                if (depth >= kMaxDepth) return;
                Il2CppObject* obj = *reinterpret_cast<Il2CppObject* const*>(slot);
                if (!obj || !seen_.insert(obj).second) return;
                Il2CppClass* ck = il2cpp::il2cpp_object_get_class(obj);
                if (!ck) return;
                const ClassPlan& sub = (ck == ti.klass && ti.sub_plan) ? *ti.sub_plan : plan_of(ck);
                scan_fields(sub, reinterpret_cast<const uint8_t*>(obj), depth + 1);
                return;
            }
            case Kind::Array: {
                Il2CppArray* arr = *reinterpret_cast<Il2CppArray* const*>(slot);
                if (!arr || !ti.elem_info || !seen_.insert(arr).second) return;
                const uintptr_t len = il2cpp::il2cpp_array_length(arr);
                if (len > 0) scan_elements(ti, arr, len, depth);
                return;
            }
            case Kind::List: {
                Il2CppObject* list = *reinterpret_cast<Il2CppObject* const*>(slot);
                if (!list || !ti.elem_info || !ti.has_field0 || !ti.has_field1 || !seen_.insert(list).second) return;
                const auto* sb = reinterpret_cast<const uint8_t*>(list);
                Il2CppArray* arr = *reinterpret_cast<Il2CppArray* const*>(sb + ti.field_off0);
                int32_t count = 0;
                std::memcpy(&count, sb + ti.field_off1, sizeof count);
                if (count <= 0 || !arr) return;
                const uintptr_t arr_len = il2cpp::il2cpp_array_length(arr);
                const uintptr_t n = uintptr_t(count) < arr_len ? uintptr_t(count) : arr_len;
                if (n > 0) scan_elements(ti, arr, n, depth);
                return;
            }
        }
    }

    void scan_elements(const TypeInfo& container, Il2CppArray* arr, uintptr_t count, int depth) {
        const TypeInfo& et = *container.elem_info;
        if (et.kind == Kind::Skip || et.kind == Kind::Primitive || et.kind == Kind::PlainStruct ||
            et.kind == Kind::PropertyName || et.kind == Kind::String || et.kind == Kind::RectOffset ||
            et.kind == Kind::AnimationCurve || et.kind == Kind::Gradient || et.kind == Kind::Unsupported)
            return;
        const auto* data = static_cast<const uint8_t*>(managed::array_data(arr));
        const int stride = container.elem_stride;
        if (!data || stride <= 0) return;
        for (uintptr_t i = 0; i < count; i++) {
            scan_value(et, data + size_t(i) * size_t(stride), depth);
        }
    }

    void (*visit_)(Object*, void*);
    void* ctx_;
    std::unordered_set<const void*> seen_;
};

constexpr int kTypeSealed = 0x0100;  // ECMA-335 TYPE_ATTRIBUTE_SEALED

// Closed-world subclass index across all loaded AOT assemblies: if a non-generic image class has no subclass in any
// loaded assembly, no runtime instance of a field typed as that class can ever be a derived subclass. Built once
// lazily when domain/image enumeration is available (mock unit tests without domain enumeration fall back to false).
struct SubclassIndex {
    bool built = false;
    bool available = false;
    std::unordered_set<const Il2CppClass*> known_classes;
    std::unordered_set<const Il2CppClass*> has_subclass;

    void ensure_built() {
        if (built) return;
        if (!il2cpp::il2cpp_domain_get || !il2cpp::il2cpp_domain_get_assemblies || !il2cpp::il2cpp_assembly_get_image ||
            !il2cpp::il2cpp_image_get_class_count || !il2cpp::il2cpp_image_get_class ||
            !il2cpp::il2cpp_class_get_parent)
            return;
        Il2CppDomain* dom = il2cpp::il2cpp_domain_get();
        if (!dom) return;
        size_t asm_count = 0;
        const Il2CppAssembly** asms = il2cpp::il2cpp_domain_get_assemblies(dom, &asm_count);
        if (!asms || asm_count == 0) return;
        built = true;
        available = true;
        for (size_t a = 0; a < asm_count; a++) {
            const Il2CppImage* img = il2cpp::il2cpp_assembly_get_image(asms[a]);
            if (!img) continue;
            const size_t n = il2cpp::il2cpp_image_get_class_count(img);
            for (size_t i = 0; i < n; i++) {
                const Il2CppClass* c = il2cpp::il2cpp_image_get_class(img, i);
                if (!c) continue;
                known_classes.insert(c);
                for (Il2CppClass* p = il2cpp::il2cpp_class_get_parent(const_cast<Il2CppClass*>(c)); p;
                     p = il2cpp::il2cpp_class_get_parent(p)) {
                    if (!has_subclass.insert(p).second) break;
                }
            }
        }
    }
};

SubclassIndex& subclass_index() {
    static SubclassIndex idx;
    return idx;
}

bool is_class_sealed(Il2CppClass* k) {
    if (!k) return false;
    if (il2cpp::il2cpp_class_get_flags && (il2cpp::il2cpp_class_get_flags(k) & kTypeSealed) != 0) return true;
    // Closed-world effectively-final check for non-generic image classes (generic instantiations stay conservative
    // because open-generic derived TypeDefs point at the open-generic base rather than each closed instantiation).
    if (il2cpp::il2cpp_class_get_type && il2cpp::il2cpp_type_get_type) {
        if (const Il2CppType* t = il2cpp::il2cpp_class_get_type(k)) {
            if (il2cpp::il2cpp_type_get_type(t) == IL2CPP_TYPE_GENERICINST) return false;
        }
    }
    SubclassIndex& idx = subclass_index();
    idx.ensure_built();
    if (!idx.available) return false;
    return idx.known_classes.count(k) != 0 && idx.has_subclass.count(k) == 0;
}

// Returns true if `root` can reach itself (or any unsealed class whose runtime subclass could cycle back) via
// Class/Struct/Array/List field edges. Used to determine when a 1-field wrapper class can safely skip visited_.
bool plan_may_cycle_to_self(const ClassPlan* root) {
    if (!root) return true;
    std::vector<const ClassPlan*> stack;
    std::unordered_set<const ClassPlan*> visited;
    stack.push_back(root);
    while (!stack.empty()) {
        const ClassPlan* cur = stack.back();
        stack.pop_back();
        for (const FieldPlan& f : cur->fields) {
            const TypeInfo& ti = f.type;
            auto follow = [&](const ClassPlan* sub, bool sealed) -> bool {
                if (!sealed) return true;  // runtime subclass could form a cycle
                if (sub == root) return true;
                if (visited.insert(sub).second) stack.push_back(sub);
                return false;
            };
            switch (ti.kind) {
                case Kind::Struct: {
                    const ClassPlan* sub = ti.sub_plan ? ti.sub_plan : &plan_of(ti.klass);
                    if (follow(sub, true)) return true;
                    break;
                }
                case Kind::Class: {
                    const ClassPlan* sub = ti.sub_plan ? ti.sub_plan : &plan_of(ti.klass);
                    if (follow(sub, is_class_sealed(ti.klass))) return true;
                    break;
                }
                case Kind::Array:
                case Kind::List: {
                    if (!ti.elem_info || ti.elem_stride <= 0) break;
                    if (ti.kind == Kind::List && (!ti.has_field0 || !ti.has_field1)) break;
                    const TypeInfo& et = *ti.elem_info;
                    if (et.kind == Kind::Struct) {
                        const ClassPlan* sub = et.sub_plan ? et.sub_plan : &plan_of(et.klass);
                        if (follow(sub, true)) return true;
                    } else if (et.kind == Kind::Class) {
                        const ClassPlan* sub = et.sub_plan ? et.sub_plan : &plan_of(et.klass);
                        if (follow(sub, is_class_sealed(et.klass))) return true;
                    }
                    break;
                }
                default:
                    break;
            }
        }
    }
    return false;
}

// Returns true iff `root`'s own serialized fields can statically reach any ObjectRef OR any unsealed [Serializable]
// class (whose runtime value could be a subclass with an ObjectRef). Handles arbitrary cycles cleanly.
bool plan_static_may_reach_ref(const ClassPlan* root) {
    if (!root) return false;
    std::vector<const ClassPlan*> stack;
    std::unordered_set<const ClassPlan*> visited;
    stack.push_back(root);
    visited.insert(root);
    while (!stack.empty()) {
        const ClassPlan* cur = stack.back();
        stack.pop_back();
        for (const FieldPlan& f : cur->fields) {
            const TypeInfo& ti = f.type;
            switch (ti.kind) {
                case Kind::ObjectRef:
                    return true;
                case Kind::Struct: {
                    const ClassPlan* sub = ti.sub_plan ? ti.sub_plan : &plan_of(ti.klass);
                    if (visited.insert(sub).second) stack.push_back(sub);
                    break;
                }
                case Kind::Class: {
                    if (!is_class_sealed(ti.klass)) return true;
                    const ClassPlan* sub = ti.sub_plan ? ti.sub_plan : &plan_of(ti.klass);
                    if (visited.insert(sub).second) stack.push_back(sub);
                    break;
                }
                case Kind::Array:
                case Kind::List: {
                    if (!ti.elem_info || ti.elem_stride <= 0) break;
                    if (ti.kind == Kind::List && (!ti.has_field0 || !ti.has_field1)) break;
                    const TypeInfo& et = *ti.elem_info;
                    if (et.kind == Kind::ObjectRef) return true;
                    if (et.kind == Kind::Struct) {
                        const ClassPlan* sub = et.sub_plan ? et.sub_plan : &plan_of(et.klass);
                        if (visited.insert(sub).second) stack.push_back(sub);
                    } else if (et.kind == Kind::Class) {
                        if (!is_class_sealed(et.klass)) return true;
                        const ClassPlan* sub = et.sub_plan ? et.sub_plan : &plan_of(et.klass);
                        if (visited.insert(sub).second) stack.push_back(sub);
                    }
                    break;
                }
                default:
                    break;
            }
        }
    }
    return false;
}

void flatten_ref_scan_fields(const ClassPlan& cur, ptrdiff_t base_offset, int struct_depth, RefScanPlan& out) {
    for (const FieldPlan& f : cur.fields) {
        const ptrdiff_t field_off = base_offset + ptrdiff_t(f.offset);
        if (field_off < 0) continue;
        const TypeInfo& ti = f.type;
        switch (ti.kind) {
            case Kind::ObjectRef:
                out.direct_refs.push_back({uint32_t(field_off), uint8_t(struct_depth)});
                if (uint8_t(struct_depth) > out.max_direct_depth) out.max_direct_depth = uint8_t(struct_depth);
                break;
            case Kind::Struct: {
                if (struct_depth >= kMaxDepth) break;
                const ClassPlan* sub = ti.sub_plan ? ti.sub_plan : &plan_of(ti.klass);
                if (!plan_static_may_reach_ref(sub)) break;
                flatten_ref_scan_fields(*sub, field_off - ptrdiff_t(g.object_header), struct_depth + 1, out);
                break;
            }
            case Kind::Class: {
                if (struct_depth >= kMaxDepth) break;
                const ClassPlan* sub = ti.sub_plan ? ti.sub_plan : &plan_of(ti.klass);
                const bool sealed = is_class_sealed(ti.klass);
                const bool sub_has_refs = plan_static_may_reach_ref(sub);
                if (sealed && !sub_has_refs) break;
                ComplexRefSlot slot;
                slot.offset = uint32_t(field_off);
                slot.op = ComplexRefSlot::Op::Class;
                slot.struct_depth = uint8_t(struct_depth);
                slot.target_sealed = sealed ? 1 : 0;
                slot.target_has_static_refs = sub_has_refs ? 1 : 0;
                slot.declared_class = ti.klass;
                slot.sub_plan = sub;
                out.complex_refs.push_back(slot);
                break;
            }
            case Kind::Array:
            case Kind::List: {
                if (!ti.elem_info || ti.elem_stride <= 0) break;
                const bool is_list_kind = (ti.kind == Kind::List);
                if (is_list_kind && (!ti.has_field0 || !ti.has_field1)) break;
                const TypeInfo& et = *ti.elem_info;
                ComplexRefSlot slot;
                slot.offset = uint32_t(field_off);
                slot.struct_depth = uint8_t(struct_depth);
                slot.elem_stride = uint32_t(ti.elem_stride);
                if (is_list_kind) {
                    slot.list_items_off = uint32_t(ti.field_off0);
                    slot.list_size_off = uint32_t(ti.field_off1);
                }
                if (et.kind == Kind::ObjectRef) {
                    slot.op = is_list_kind ? ComplexRefSlot::Op::ListObjRef : ComplexRefSlot::Op::ArrayObjRef;
                    out.complex_refs.push_back(slot);
                } else if (et.kind == Kind::Struct) {
                    if (struct_depth >= kMaxDepth) break;
                    const ClassPlan* sub = et.sub_plan ? et.sub_plan : &plan_of(et.klass);
                    if (!plan_static_may_reach_ref(sub)) break;
                    slot.op = is_list_kind ? ComplexRefSlot::Op::ListStruct : ComplexRefSlot::Op::ArrayStruct;
                    slot.sub_plan = sub;
                    out.complex_refs.push_back(slot);
                } else if (et.kind == Kind::Class) {
                    if (struct_depth >= kMaxDepth) break;
                    const ClassPlan* sub = et.sub_plan ? et.sub_plan : &plan_of(et.klass);
                    const bool sealed = is_class_sealed(et.klass);
                    const bool sub_has_refs = plan_static_may_reach_ref(sub);
                    if (sealed && !sub_has_refs) break;
                    slot.op = is_list_kind ? ComplexRefSlot::Op::ListClass : ComplexRefSlot::Op::ArrayClass;
                    slot.target_sealed = sealed ? 1 : 0;
                    slot.target_has_static_refs = sub_has_refs ? 1 : 0;
                    slot.declared_class = et.klass;
                    slot.sub_plan = sub;
                    out.complex_refs.push_back(slot);
                }
                break;
            }
            default:
                break;
        }
    }
}

const RefScanPlan& ref_scan_plan_of(const ClassPlan& plan) {
    if (!plan.ref_scan.built) {
        plan.ref_scan.built = true;
        flatten_ref_scan_fields(plan, 0, 0, plan.ref_scan);
        plan.ref_scan.has_any = !plan.ref_scan.direct_refs.empty() || !plan.ref_scan.complex_refs.empty();
        plan.ref_scan.skip_visited =
            plan.ref_scan.complex_refs.empty() ||
            (plan.ref_scan.direct_refs.empty() && plan.ref_scan.complex_refs.size() == 1 &&
             !plan_may_cycle_to_self(&plan));
    }
    return plan.ref_scan;
}

// Flat open-addressed visited pointer set with per-entry min-depth tracking (no per-node heap allocations).
struct FastVisitedSet {
    struct Entry {
        const void* ptr = nullptr;
        uint8_t min_depth = 0;
    };
    static constexpr size_t kInlineCap = 8;
    Entry inline_entries[kInlineCap];
    size_t inline_used = 0;
    std::vector<Entry> slots;
    size_t used = 0;

    static size_t hash_ptr(const void* p) {
        uint64_t x = uint64_t(reinterpret_cast<uintptr_t>(p)) >> 3;
        x *= 0x9E3779B97F4A7C15ull;
        return size_t(x ^ (x >> 29));
    }

    void rehash(size_t next_cap) {
        std::vector<Entry> grown(next_cap);
        const size_t mask = next_cap - 1;
        auto place = [&](const Entry& e) {
            size_t idx = hash_ptr(e.ptr) & mask;
            while (grown[idx].ptr) idx = (idx + 1) & mask;
            grown[idx] = e;
        };
        if (slots.empty()) {
            for (size_t i = 0; i < inline_used; i++) place(inline_entries[i]);
            used = inline_used;
        } else {
            for (const Entry& e : slots)
                if (e.ptr) place(e);
        }
        slots.swap(grown);
    }

    // Returns true if `ptr` has not yet been scanned at <= `depth`, and records `depth`.
    bool enter(const void* ptr, int depth) {
        const uint8_t d = uint8_t(depth);
        if (slots.empty()) {
            for (size_t i = 0; i < inline_used; i++) {
                if (inline_entries[i].ptr == ptr) {
                    if (d < inline_entries[i].min_depth) {
                        inline_entries[i].min_depth = d;
                        return true;
                    }
                    return false;
                }
            }
            if (inline_used < kInlineCap) {
                inline_entries[inline_used++] = {ptr, d};
                return true;
            }
            rehash(64);
        }
        if ((used + 1) * 10 > slots.size() * 7) rehash(slots.size() * 2);
        const size_t mask = slots.size() - 1;
        size_t idx = hash_ptr(ptr) & mask;
        while (slots[idx].ptr) {
            if (slots[idx].ptr == ptr) {
                if (d < slots[idx].min_depth) {
                    slots[idx].min_depth = d;
                    return true;
                }
                return false;
            }
            idx = (idx + 1) & mask;
        }
        slots[idx] = {ptr, d};
        used++;
        return true;
    }
};

class FastRefScanner {
public:
    FastRefScanner(FastVisitedSet& visited, void (*visit)(Object*, void*), void* ctx,
                   std::vector<intptr_t>* batch_ptrs = nullptr, std::vector<Object*>* batch_resolved = nullptr)
        : visited_(visited), visit_(visit), ctx_(ctx), batch_ptrs_(batch_ptrs), batch_resolved_(batch_resolved) {}

    void scan_plan(const ClassPlan& plan, const uint8_t* base, int depth) {
        const RefScanPlan& rp = ref_scan_plan_of(plan);
        if (!rp.has_any) return;

        if (!rp.direct_refs.empty()) {
            if (depth + int(rp.max_direct_depth) <= kMaxDepth) {
                for (const DirectRefSlot& d : rp.direct_refs) {
                    visit_obj_ref(*reinterpret_cast<Il2CppObject* const*>(base + d.offset));
                }
            } else {
                for (const DirectRefSlot& d : rp.direct_refs) {
                    if (d.struct_depth > 0 && depth + int(d.struct_depth) > kMaxDepth) continue;
                    visit_obj_ref(*reinterpret_cast<Il2CppObject* const*>(base + d.offset));
                }
            }
        }

        for (const ComplexRefSlot& slot : rp.complex_refs) {
            const int eff_depth = depth + int(slot.struct_depth);
            if (slot.struct_depth > 0 && eff_depth > kMaxDepth) continue;
            const uint8_t* ptr = base + slot.offset;
            switch (slot.op) {
                case ComplexRefSlot::Op::Class: {
                    if (eff_depth >= kMaxDepth) break;
                    Il2CppObject* obj = *reinterpret_cast<Il2CppObject* const*>(ptr);
                    if (!obj) break;
                    scan_class_obj(slot, obj, eff_depth);
                    break;
                }
                case ComplexRefSlot::Op::ArrayObjRef: {
                    Il2CppArray* arr = *reinterpret_cast<Il2CppArray* const*>(ptr);
                    if (!arr) break;
                    const uintptr_t len = il2cpp::il2cpp_array_length(arr);
                    if (len == 0 || !visited_.enter(arr, 0)) break;
                    scan_objref_elements(arr, len, slot.elem_stride);
                    break;
                }
                case ComplexRefSlot::Op::ArrayStruct: {
                    if (eff_depth >= kMaxDepth) break;
                    Il2CppArray* arr = *reinterpret_cast<Il2CppArray* const*>(ptr);
                    if (!arr) break;
                    const uintptr_t len = il2cpp::il2cpp_array_length(arr);
                    if (len == 0 || !visited_.enter(arr, eff_depth)) break;
                    scan_struct_elements(*slot.sub_plan, arr, len, slot.elem_stride, eff_depth);
                    break;
                }
                case ComplexRefSlot::Op::ArrayClass: {
                    if (eff_depth >= kMaxDepth) break;
                    Il2CppArray* arr = *reinterpret_cast<Il2CppArray* const*>(ptr);
                    if (!arr) break;
                    const uintptr_t len = il2cpp::il2cpp_array_length(arr);
                    if (len == 0 || !visited_.enter(arr, eff_depth)) break;
                    scan_class_elements(slot, arr, len, eff_depth);
                    break;
                }
                case ComplexRefSlot::Op::ListObjRef: {
                    Il2CppObject* list = *reinterpret_cast<Il2CppObject* const*>(ptr);
                    if (!list) break;
                    Il2CppArray* arr = nullptr;
                    const uintptr_t n = read_list_slice(list, slot, arr);
                    if (n == 0 || !visited_.enter(list, 0)) break;
                    scan_objref_elements(arr, n, slot.elem_stride);
                    break;
                }
                case ComplexRefSlot::Op::ListStruct: {
                    if (eff_depth >= kMaxDepth) break;
                    Il2CppObject* list = *reinterpret_cast<Il2CppObject* const*>(ptr);
                    if (!list) break;
                    Il2CppArray* arr = nullptr;
                    const uintptr_t n = read_list_slice(list, slot, arr);
                    if (n == 0 || !visited_.enter(list, eff_depth)) break;
                    scan_struct_elements(*slot.sub_plan, arr, n, slot.elem_stride, eff_depth);
                    break;
                }
                case ComplexRefSlot::Op::ListClass: {
                    if (eff_depth >= kMaxDepth) break;
                    Il2CppObject* list = *reinterpret_cast<Il2CppObject* const*>(ptr);
                    if (!list) break;
                    Il2CppArray* arr = nullptr;
                    const uintptr_t n = read_list_slice(list, slot, arr);
                    if (n == 0 || !visited_.enter(list, eff_depth)) break;
                    scan_class_elements(slot, arr, n, eff_depth);
                    break;
                }
            }
        }
    }

private:
    static constexpr size_t kBatchFlushThreshold = 512;

    inline void visit_obj_ref(Il2CppObject* ref) {
        if (!ref) return;
        const intptr_t ptr = managed::cached_ptr(ref);
        if (!ptr) return;
        if (batch_ptrs_) {
            batch_ptrs_->push_back(ptr);
            if (batch_ptrs_->size() >= kBatchFlushThreshold) flush_batch();
            return;
        }
        if (Object* nat = object_from_ptr(ptr)) {
            if (!nat->is_destroyed()) visit_(nat, ctx_);
        }
    }

    void flush_batch() {
        batch_resolved_->clear();
        resolve_live_object_ptrs(batch_ptrs_->data(), batch_ptrs_->size(), *batch_resolved_);
        batch_ptrs_->clear();
        for (Object* nat : *batch_resolved_) visit_(nat, ctx_);
    }

    static inline uintptr_t read_list_slice(Il2CppObject* list, const ComplexRefSlot& slot, Il2CppArray*& arr_out) {
        const auto* sb = reinterpret_cast<const uint8_t*>(list);
        Il2CppArray* arr = *reinterpret_cast<Il2CppArray* const*>(sb + slot.list_items_off);
        int32_t count = 0;
        std::memcpy(&count, sb + slot.list_size_off, sizeof count);
        if (count <= 0 || !arr) return 0;
        arr_out = arr;
        const uintptr_t arr_len = il2cpp::il2cpp_array_length(arr);
        return uintptr_t(count) < arr_len ? uintptr_t(count) : arr_len;
    }

    void scan_class_obj(const ComplexRefSlot& slot, Il2CppObject* obj, int eff_depth) {
        const ClassPlan* sub = nullptr;
        if (slot.target_sealed) {
            sub = slot.sub_plan;
        } else {
            Il2CppClass* ck = il2cpp::il2cpp_object_get_class(obj);
            if (!ck) return;
            if (ck == slot.declared_class) {
                if (!slot.target_has_static_refs) return;
                sub = slot.sub_plan;
            } else {
                sub = &plan_of(ck);
            }
        }
        const RefScanPlan& srp = ref_scan_plan_of(*sub);
        if (!srp.has_any) return;
        if (!srp.skip_visited && !visited_.enter(obj, eff_depth)) return;
        scan_plan(*sub, reinterpret_cast<const uint8_t*>(obj), eff_depth + 1);
    }

    void scan_objref_elements(Il2CppArray* arr, uintptr_t count, uint32_t stride) {
        const auto* data = static_cast<const uint8_t*>(managed::array_data(arr));
        if (!data) return;
        if (stride == sizeof(Il2CppObject*)) {
            const auto* refs = reinterpret_cast<Il2CppObject* const*>(data);
            for (uintptr_t i = 0; i < count; i++) visit_obj_ref(refs[i]);
        } else {
            for (uintptr_t i = 0; i < count; i++) {
                visit_obj_ref(*reinterpret_cast<Il2CppObject* const*>(data + size_t(i) * size_t(stride)));
            }
        }
    }

    void scan_struct_elements(const ClassPlan& elem_plan, Il2CppArray* arr, uintptr_t count, uint32_t stride,
                              int eff_depth) {
        const auto* data = static_cast<const uint8_t*>(managed::array_data(arr));
        if (!data) return;
        for (uintptr_t i = 0; i < count; i++) {
            const uint8_t* elem = data + size_t(i) * size_t(stride);
            scan_plan(elem_plan, elem - g.object_header, eff_depth + 1);
        }
    }

    void scan_class_elements(const ComplexRefSlot& slot, Il2CppArray* arr, uintptr_t count, int eff_depth) {
        const auto* data = static_cast<const uint8_t*>(managed::array_data(arr));
        if (!data) return;
        const uint32_t stride = slot.elem_stride;
        for (uintptr_t i = 0; i < count; i++) {
            Il2CppObject* obj = *reinterpret_cast<Il2CppObject* const*>(data + size_t(i) * size_t(stride));
            if (obj) scan_class_obj(slot, obj, eff_depth);
        }
    }

    FastVisitedSet& visited_;
    void (*visit_)(Object*, void*);
    void* ctx_;
    std::vector<intptr_t>* batch_ptrs_ = nullptr;
    std::vector<Object*>* batch_resolved_ = nullptr;
};

int g_fast_ref_scan_override = -1;

bool fast_ref_scan_enabled() {
    if (g_fast_ref_scan_override >= 0) return g_fast_ref_scan_override != 0;
    static const bool enabled = [] {
        const bool on = env_switch("RADICAL_UNLOAD_FAST_REF_SCAN", true);
        if (!on) RLOG("assets", "RADICAL_UNLOAD_FAST_REF_SCAN=0: using legacy per-instance RefScanner");
        return on;
    }();
    return enabled;
}

}  // namespace

void set_fast_ref_scan_for_test(int mode) { g_fast_ref_scan_override = mode; }

struct ManagedRefScanSession::Impl {
    FastVisitedSet visited;
    std::vector<intptr_t> pending_ptrs;
    std::vector<Object*> resolved;
};

ManagedRefScanSession::ManagedRefScanSession() : impl_(new Impl()) {
    impl_->pending_ptrs.reserve(512);
    impl_->resolved.reserve(512);
}

ManagedRefScanSession::~ManagedRefScanSession() { delete impl_; }

void ManagedRefScanSession::scan(Il2CppObject* obj, Il2CppClass* klass, void (*visit)(Object*, void*), void* ctx) {
    if (!obj || !klass || !visit || !il2cpp::il2cpp_object_get_class) return;
    init_globals();
    const ClassPlan& plan = plan_of(klass);
    if (!fast_ref_scan_enabled()) {
        RefScanner scanner(visit, ctx);
        scanner.scan_fields(plan, reinterpret_cast<const uint8_t*>(obj), 0);
        return;
    }
    const RefScanPlan& rp = ref_scan_plan_of(plan);
    if (!rp.has_any) return;
    FastRefScanner scanner(impl_->visited, visit, ctx, &impl_->pending_ptrs, &impl_->resolved);
    scanner.scan_plan(plan, reinterpret_cast<const uint8_t*>(obj), 0);
}

void ManagedRefScanSession::flush(void (*visit)(Object*, void*), void* ctx) {
    if (!impl_ || !visit || impl_->pending_ptrs.empty()) return;
    impl_->resolved.clear();
    resolve_live_object_ptrs(impl_->pending_ptrs.data(), impl_->pending_ptrs.size(), impl_->resolved);
    impl_->pending_ptrs.clear();
    for (Object* nat : impl_->resolved) visit(nat, ctx);
}

void for_each_managed_object_ref(Il2CppObject* obj, Il2CppClass* klass, void (*visit)(Object*, void*), void* ctx) {
    if (!obj || !klass || !visit || !il2cpp::il2cpp_object_get_class) return;
    init_globals();
    const ClassPlan& plan = plan_of(klass);
    if (!fast_ref_scan_enabled()) {
        RefScanner scanner(visit, ctx);
        scanner.scan_fields(plan, reinterpret_cast<const uint8_t*>(obj), 0);
        return;
    }
    const RefScanPlan& rp = ref_scan_plan_of(plan);
    if (!rp.has_any) return;
    FastVisitedSet visited;
    FastRefScanner scanner(visited, visit, ctx);
    scanner.scan_plan(plan, reinterpret_cast<const uint8_t*>(obj), 0);
}

void collect_managed_object_refs(Il2CppObject* obj, Il2CppClass* klass, std::vector<Object*>& out) {
    for_each_managed_object_ref(
        obj, klass,
        [](Object* target, void* ctx) { static_cast<std::vector<Object*>*>(ctx)->push_back(target); }, &out);
}

void clone_managed_fields(Il2CppObject* src, Il2CppObject* dst, Il2CppClass* klass, const ObjectRemap& remap) {
    if (!src || !dst || !klass) return;
    init_globals();
    const ClassPlan& plan = plan_of(klass);
    if (plan.before_serialize) {
        managed::invoke(plan.before_serialize, src, nullptr, plan.before_serialize_what.c_str());
        // OnBeforeSerialize may have destroyed src or dst; skip cloning if either native object is gone.
        if (plan.is_unity_object) {
            if (!object_from_ptr(managed::cached_ptr(src)) || !object_from_ptr(managed::cached_ptr(dst))) return;
        }
    }
    Cloner cloner(remap);
    cloner.clone_fields(plan, reinterpret_cast<uint8_t*>(src), reinterpret_cast<uint8_t*>(dst), dst, 0);
    if (plan.after_deserialize) {
        if (plan.is_unity_object && !object_from_ptr(managed::cached_ptr(dst))) return;
        managed::invoke(plan.after_deserialize, dst, nullptr, plan.after_deserialize_what.c_str());
    }
}

void clone_managed_fields(Il2CppObject* src, Il2CppObject* dst, Il2CppClass* klass,
                          const std::unordered_map<Object*, Object*>& remap) {
    ObjectRemap flat;
    flat.scene_objects_only = false;
    if (!remap.empty()) {
        flat.reserve(remap.size());
        for (const auto& [k, v] : remap) flat.insert(k, v);
    }
    clone_managed_fields(src, dst, klass, flat);
}

struct StringPoolScope::Impl {
    ScopedStringPool pool;
    ScopedStringPool* prev = nullptr;
};

StringPoolScope::StringPoolScope() {
    if (t_string_pool) return;  // reuse outer scope
    init_globals();
    impl_ = new Impl();
    impl_->prev = t_string_pool;
    t_string_pool = &impl_->pool;
}

StringPoolScope::~StringPoolScope() {
    if (!impl_) return;
    t_string_pool = impl_->prev;
    delete impl_;
}

}  // namespace radical::assets
