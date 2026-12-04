#include "assets/managed_fields.h"

#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "assets/assets.h"
#include "core/log.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "serialize/io.h"

namespace radical::assets {

namespace {

namespace ser = serialize;

constexpr int kMaxDepth = 10;  // Unity's serialization depth limit for nested classes

enum class Kind : uint8_t {
    Skip,         // not serialized by Unity: not in the data
    Primitive,    // size bytes, copied
    String,
    ObjectRef,    // PPtr
    PlainStruct,  // a UnityEngine struct whose serialized form is its managed layout
    Struct,       // [Serializable] user struct: its fields, recursively
    Class,        // [Serializable] user class: its fields, recursively
    Array,        // T[]
    List,         // List<T>
    Unsupported,  // serialized by Unity, but not by us: stop
};

struct TypeInfo {
    Kind kind = Kind::Skip;
    Il2CppClass* klass = nullptr;  // the field's class (array/list: the container)
    int size = 0;                  // Primitive / PlainStruct: bytes; Primitive bool: 1
    bool is_bool = false;
    Il2CppClass* elem = nullptr;   // Array / List: element class
    std::string why;               // Unsupported: what
};

struct Globals {
    bool ready = false;
    Il2CppClass* serialize_field = nullptr;
    Il2CppClass* serialize_reference = nullptr;
    Il2CppClass* scriptable_object = nullptr;
    uint32_t object_header = 16;
};
Globals g;

void init_globals() {
    if (g.ready) return;
    g.ready = true;
    g.serialize_field = managed::find_class("UnityEngine", "SerializeField");
    g.serialize_reference = managed::find_class("UnityEngine", "SerializeReference");
    g.scriptable_object = managed::find_class("UnityEngine", "ScriptableObject");
    if (Il2CppClass* obj = managed::find_class("System", "Object"))
        g.object_header = uint32_t(il2cpp::il2cpp_class_instance_size(obj));
    if (!g.serialize_field) RWARN("fields", "UnityEngine.SerializeField not in this build: only public fields are read");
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
    static const P table[] = {{"Vector2", 8},  {"Vector3", 12},    {"Vector4", 16},  {"Quaternion", 16},
                              {"Color", 16},   {"Color32", 4},     {"Rect", 16},     {"Bounds", 24},
                              {"LayerMask", 4}, {"Vector2Int", 8}, {"Vector3Int", 12}, {"RectInt", 16},
                              {"BoundsInt", 24}};
    for (const P& p : table)
        if (std::strcmp(p.name, name) == 0) return p.size;
    return 0;
}

// UnityEngine types with native serialization we don't reproduce.
bool natively_serialized(Il2CppClass* k) {
    static const char* names[] = {"AnimationCurve", "Gradient", "GUIStyle", "RectOffset", "Matrix4x4", "Hash128",
                                  "SphericalHarmonicsL2", "PropertyName", "LazyLoadReference`1",
                                  "ExposedReference`1", "GUIContent"};
    const char* n = il2cpp::il2cpp_class_get_name(k);
    for (const char* s : names)
        if (std::strcmp(s, n) == 0) return true;
    return false;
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

// A field type with no class metadata in this build (an AOT backend left it out). Unity may write
// anything from zero bytes to a nested struct for it, so reading on would desync every later field:
// stop instead. CoreLib/BCL types are the exception, since Unity serializes none of them beyond the
// primitives, string and List<T> handled before this.
TypeInfo unresolved_type(Il2CppClass* k, TypeInfo ti) {
    Il2CppClass* outer = k;
    while (Il2CppClass* decl = il2cpp::il2cpp_class_get_declaring_type(outer)) outer = decl;
    const char* ns = il2cpp::il2cpp_class_get_namespace(outer);
    if (ns && (std::strcmp(ns, "System") == 0 || std::strncmp(ns, "System.", 7) == 0 ||
               std::strcmp(ns, "Microsoft") == 0 || std::strncmp(ns, "Microsoft.", 10) == 0 ||
               std::strncmp(ns, "Internal", 8) == 0 || std::strncmp(ns, "Dn2Cpp", 6) == 0))
        return ti;
    std::string name = managed::class_full_name(k);
    ti.kind = Kind::Unsupported;
    ti.why = name + " (no class metadata in this build: its serialized size is unknown)";
    static std::mutex mu;
    static std::unordered_set<std::string> logged;
    std::lock_guard<std::mutex> lk(mu);
    if (logged.insert(name).second)
        RERROR("fields", "serialized field type %s has no class metadata in this build; objects with such a field "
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
        TypeInfo et = classify_class(e, true);
        if (et.kind == Kind::Skip) return ti;
        if (et.kind == Kind::Unsupported) return et;
        ti.kind = Kind::Array;
        ti.elem = e;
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
        TypeInfo et = classify_class(e, true);
        if (et.kind == Kind::Skip) return ti;
        if (et.kind == Kind::Unsupported) return et;
        ti.kind = Kind::List;
        ti.elem = e;
        return ti;
    }
    if (!il2cpp::il2cpp_class_get_image(k)) return unresolved_type(k, ti);
    if (!valuetype && managed::is_subclass(k, managed::classes.object)) {
        ti.kind = Kind::ObjectRef;
        return ti;
    }
    if (in_unity_engine(k)) {
        if (valuetype) {
            if (int s = plain_struct_size(il2cpp::il2cpp_class_get_name(k))) {
                uint32_t align = 0;
                if (il2cpp::il2cpp_class_value_size(k, &align) == s) {
                    ti.kind = Kind::PlainStruct;
                    ti.size = s;
                    return ti;
                }
            }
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

TypeInfo classify(const Il2CppType* type, bool as_element) {
    int t = il2cpp::il2cpp_type_get_type(type);
    if (t == IL2CPP_TYPE_OBJECT || t == IL2CPP_TYPE_I || t == IL2CPP_TYPE_U || t == IL2CPP_TYPE_PTR ||
        t == IL2CPP_TYPE_FNPTR || t == IL2CPP_TYPE_VAR || t == IL2CPP_TYPE_MVAR)
        return TypeInfo{};
    Il2CppClass* k = il2cpp::il2cpp_class_from_type(type);
    if (!k) return TypeInfo{};
    return classify_class(k, as_element);
}

struct FieldPlan {
    FieldInfo* field;
    const char* name;
    size_t offset;
    TypeInfo type;
    bool reference;  // [SerializeReference]
};

// Serialized fields of a class, bases first; cached.
const std::vector<FieldPlan>& plan_of(Il2CppClass* klass) {
    static std::unordered_map<Il2CppClass*, std::vector<FieldPlan>> cache;
    auto it = cache.find(klass);
    if (it != cache.end()) return it->second;
    std::vector<Il2CppClass*> chain;
    for (Il2CppClass* k = klass; k; k = il2cpp::il2cpp_class_get_parent(k)) {
        if (k == managed::classes.mono_behaviour || k == g.scriptable_object || k == managed::classes.object) break;
        const char* ns = il2cpp::il2cpp_class_get_namespace(k);
        const char* n = il2cpp::il2cpp_class_get_name(k);
        if (std::strcmp(ns, "System") == 0 && (std::strcmp(n, "Object") == 0 || std::strcmp(n, "ValueType") == 0)) break;
        chain.insert(chain.begin(), k);
    }
    std::vector<FieldPlan> plan;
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
            if (p.type.kind != Kind::Skip) plan.push_back(p);
        }
    }
    return cache.emplace(klass, std::move(plan)).first->second;
}

class Reader {
public:
    Reader(const uint8_t* data, size_t size, ser::SerializedFile* file, const std::string& what)
        : r_(data, size), file_(file), what_(what) {}

    ser::ByteReader& r() { return r_; }
    std::string error;
    std::string summary;
    size_t top_fields = 0;

    // Reads the fields of `klass` into memory where field offsets are relative to `base`
    // (an object, or an unboxed struct minus the object header). `holder` owns the memory, for
    // write barriers.
    bool read_fields(Il2CppClass* klass, uint8_t* base, Il2CppObject* holder, int depth, const std::string& path) {
        for (const FieldPlan& f : plan_of(klass)) {
            std::string fpath = path.empty() ? f.name : path + "." + f.name;
            std::string value;
            if (!read_value(f.type, base + f.offset, holder, depth, fpath, depth == 0 ? &value : nullptr)) return false;
            r_.align(4);
            if (!r_.ok()) return fail(fpath, "ran past the end of the data");
            if (depth == 0) {
                top_fields++;
                if (!summary.empty()) summary += "; ";
                summary += fpath + "=" + value;
            }
        }
        return true;
    }

private:
    bool fail(const std::string& path, const std::string& why) {
        if (error.empty()) {
            char at[64];
            std::snprintf(at, sizeof at, " (at byte %llu of %llu)", (unsigned long long)r_.pos(), (unsigned long long)r_.size());
            error = path + ": " + why + at;
        }
        return false;
    }

    // Reads one value of type ti into `slot` (the field or element storage).
    bool read_value(const TypeInfo& ti, uint8_t* slot, Il2CppObject* holder, int depth, const std::string& path,
                    std::string* text) {
        switch (ti.kind) {
            case Kind::Skip:
                return true;
            case Kind::Unsupported:
                return fail(path, "unsupported type " + (ti.why.empty() ? managed::class_full_name(ti.klass) : ti.why));
            case Kind::Primitive: {
                uint8_t buf[8] = {0};
                r_.bytes(buf, size_t(ti.size));
                if (ti.is_bool) buf[0] = buf[0] ? 1 : 0;
                std::memcpy(slot, buf, size_t(ti.size));
                if (text) *text = describe_primitive(ti, buf);
                return r_.ok() || fail(path, "ran past the end of the data");
            }
            case Kind::String: {
                std::string s;
                if (!r_.aligned_string(s)) return fail(path, "bad string");
                Il2CppString* str = il2cpp::il2cpp_string_new_len(s.data(), uint32_t(s.size()));
                managed::store_ref(holder, slot, reinterpret_cast<Il2CppObject*>(str));
                if (text) *text = "\"" + s + "\"";
                return true;
            }
            case Kind::ObjectRef: {
                ser::unity::PPtr p;
                p.file_id = r_.i32();
                p.path_id = r_.i64();
                if (!r_.ok()) return fail(path, "ran past the end of the data");
                Il2CppObject* value = nullptr;
                if (!p.null()) {
                    Object* o = load(file_, p);
                    value = managed(o);
                    if (value && !managed::is_subclass(il2cpp::il2cpp_object_get_class(value), ti.klass)) {
                        RWARN("fields", "%s.%s: PPtr (%d, %lld) is a %s, not a %s: left null", what_.c_str(), path.c_str(),
                              p.file_id, (long long)p.path_id,
                              managed::class_full_name(il2cpp::il2cpp_object_get_class(value)).c_str(),
                              managed::class_full_name(ti.klass).c_str());
                        value = nullptr;
                    }
                }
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
                r_.bytes(slot, size_t(ti.size));
                if (text) *text = managed::class_full_name(ti.klass) + "{...}";
                return r_.ok() || fail(path, "ran past the end of the data");
            }
            case Kind::Struct: {
                if (depth >= kMaxDepth) return true;
                if (text) *text = managed::class_full_name(ti.klass) + "{...}";
                return read_fields(ti.klass, slot - g.object_header, holder, depth + 1, path);
            }
            case Kind::Class: {
                if (depth >= kMaxDepth) return true;
                Il2CppObject* obj = *reinterpret_cast<Il2CppObject**>(slot);
                if (!obj) obj = construct(ti.klass, path);
                if (!obj) return fail(path, "cannot create " + managed::class_full_name(ti.klass));
                managed::store_ref(holder, slot, obj);
                if (text) *text = managed::class_full_name(ti.klass) + "{...}";
                return read_fields(ti.klass, reinterpret_cast<uint8_t*>(obj), obj, depth + 1, path);
            }
            case Kind::Array:
            case Kind::List: {
                int32_t count = r_.i32();
                // Every serialized element takes at least a byte, except structs without
                // serialized fields; the cap only guards the allocation against bad data.
                if (!r_.ok() || count < 0 || count > (1 << 24))
                    return fail(path, "bad element count " + std::to_string(count));
                Il2CppArray* arr = il2cpp::il2cpp_array_new(ti.elem, uintptr_t(count));
                if (!read_elements(ti.elem, arr, count, depth, path)) return false;
                r_.align(4);
                if (ti.kind == Kind::Array) {
                    managed::store_ref(holder, slot, reinterpret_cast<Il2CppObject*>(arr));
                } else {
                    Il2CppObject* list = *reinterpret_cast<Il2CppObject**>(slot);
                    if (!list) list = construct(ti.klass, path);
                    if (!list) return fail(path, "cannot create " + managed::class_full_name(ti.klass));
                    FieldInfo* items = il2cpp::il2cpp_class_get_field_from_name(ti.klass, "_items");
                    FieldInfo* size = il2cpp::il2cpp_class_get_field_from_name(ti.klass, "_size");
                    if (!items || !size) return fail(path, "List<T> without _items/_size");
                    uint8_t* lb = reinterpret_cast<uint8_t*>(list);
                    managed::store_ref(list, lb + il2cpp::il2cpp_field_get_offset(items),
                                       reinterpret_cast<Il2CppObject*>(arr));
                    std::memcpy(lb + il2cpp::il2cpp_field_get_offset(size), &count, sizeof count);
                    managed::store_ref(holder, slot, list);
                }
                if (text)
                    *text = managed::class_full_name(ti.elem) + (ti.kind == Kind::Array ? "[" : " List[") +
                            std::to_string(count) + "]";
                return true;
            }
        }
        return true;
    }

    bool read_elements(Il2CppClass* elem, Il2CppArray* arr, int32_t count, int depth, const std::string& path) {
        TypeInfo et = classify_class(elem, true);
        uint8_t* data = static_cast<uint8_t*>(managed::array_data(arr));
        int stride = il2cpp::il2cpp_class_array_element_size(elem);
        Il2CppObject* holder = reinterpret_cast<Il2CppObject*>(arr);
        if (et.kind == Kind::Primitive || et.kind == Kind::PlainStruct) {
            size_t bytes = size_t(count) * size_t(et.size);
            if (stride != et.size) return fail(path, "element size mismatch");
            if (!r_.bytes(data, bytes)) return fail(path + "[]", "ran past the end of the data");
            if (et.is_bool)
                for (int32_t i = 0; i < count; i++) data[i] = data[i] ? 1 : 0;
            return true;
        }
        for (int32_t i = 0; i < count; i++) {
            std::string ep = path + "[" + std::to_string(i) + "]";
            if (!read_value(et, data + size_t(i) * size_t(stride), holder, depth, ep, nullptr)) return false;
        }
        return true;
    }

    Il2CppObject* construct(Il2CppClass* k, const std::string& path) {
        Il2CppObject* obj = il2cpp::il2cpp_object_new(k);
        if (!obj) return nullptr;
        if (const MethodInfo* ctor = il2cpp::il2cpp_class_get_method_from_name(k, ".ctor", 0)) {
            std::string w = what_ + "." + path + " .ctor";
            managed::invoke(ctor, obj, nullptr, w.c_str());
        }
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
    std::string what_;
};

}  // namespace

FieldReadResult read_managed_fields(Il2CppObject* obj, Il2CppClass* klass, const uint8_t* data, size_t size,
                                    ser::SerializedFile* file, const std::string& what) {
    init_globals();
    FieldReadResult res;
    Reader rd(data, size, file, what);
    bool ok = rd.read_fields(klass, reinterpret_cast<uint8_t*>(obj), obj, 0, "");
    res.consumed = rd.r().pos();
    res.fields = rd.top_fields;
    res.summary = rd.summary;
    if (!ok) {
        res.error = rd.error;
        RWARN("fields", "%s: stopped: %s; later fields keep their constructor values", what.c_str(), res.error.c_str());
    } else if (res.consumed != size) {
        res.error = "read " + std::to_string(res.consumed) + " of " + std::to_string(size) +
                    " bytes: the field rules and the data disagree";
        RWARN("fields", "%s: %s", what.c_str(), res.error.c_str());
    } else {
        res.complete = true;
    }
    return res;
}

}  // namespace radical::assets
