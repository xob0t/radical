#include "assets/managed_fields.h"

#include <cstdio>
#include <cstring>
#include <unordered_map>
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
    RectOffset,   // UnityEngine.RectOffset (4 int32s: left, right, top, bottom)
    AnimationCurve,  // UnityEngine.AnimationCurve (vector<Keyframe> + pre/post infinity + rotationOrder)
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
    Il2CppClass* serialization_callback_receiver = nullptr;
    uint32_t object_header = 16;
};
Globals g;

void init_globals() {
    if (g.ready) return;
    g.ready = true;
    g.serialize_field = managed::find_class("UnityEngine", "SerializeField");
    g.serialize_reference = managed::find_class("UnityEngine", "SerializeReference");
    g.scriptable_object = managed::find_class("UnityEngine", "ScriptableObject");
    g.serialization_callback_receiver = managed::find_class("UnityEngine", "ISerializationCallbackReceiver");
    if (Il2CppClass* obj = managed::find_class("System", "Object"))
        g.object_header = uint32_t(il2cpp::il2cpp_class_instance_size(obj));
    if (!g.serialize_field) RWARN("fields", "UnityEngine.SerializeField not in this build: only public fields are read");
}

void call_before_serialize(Il2CppObject* obj, Il2CppClass* klass, const std::string& what) {
    if (!obj || !klass || !g.serialization_callback_receiver) return;
    if (!managed::is_subclass(klass, g.serialization_callback_receiver)) return;
    const MethodInfo* m = nullptr;
    for (Il2CppClass* k = klass; k && !m; k = il2cpp::il2cpp_class_get_parent(k)) {
        m = il2cpp::il2cpp_class_get_method_from_name(k, "UnityEngine.ISerializationCallbackReceiver.OnBeforeSerialize", 0);
        if (!m) m = il2cpp::il2cpp_class_get_method_from_name(k, "OnBeforeSerialize", 0);
    }
    if (m) managed::invoke(m, obj, nullptr, (what + ".OnBeforeSerialize").c_str());
}

void call_after_deserialize(Il2CppObject* obj, Il2CppClass* klass, const std::string& what) {
    if (!obj || !klass || !g.serialization_callback_receiver) return;
    if (!managed::is_subclass(klass, g.serialization_callback_receiver)) return;
    const MethodInfo* m = nullptr;
    for (Il2CppClass* k = klass; k && !m; k = il2cpp::il2cpp_class_get_parent(k)) {
        m = il2cpp::il2cpp_class_get_method_from_name(k, "UnityEngine.ISerializationCallbackReceiver.OnAfterDeserialize", 0);
        if (!m) m = il2cpp::il2cpp_class_get_method_from_name(k, "OnAfterDeserialize", 0);
    }
    if (m) managed::invoke(m, obj, nullptr, (what + ".OnAfterDeserialize").c_str());
}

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
                              {"BoundsInt", 24}, {"Matrix4x4", 64}, {"PropertyName", 4}, {"Hash128", 16}};
    for (const P& p : table)
        if (std::strcmp(p.name, name) == 0) return p.size;
    return 0;
}

// UnityEngine types with native serialization we don't reproduce.
bool natively_serialized(Il2CppClass* k) {
    static const char* names[] = {"Gradient", "GUIStyle", "SphericalHarmonicsL2", "LazyLoadReference`1",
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
            return ti;
        }
        if (std::strcmp(n, "AnimationCurve") == 0) {
            ti.kind = Kind::AnimationCurve;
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
                if (!read_fields(ti.klass, reinterpret_cast<uint8_t*>(obj), obj, depth + 1, path)) return false;
                call_after_deserialize(obj, ti.klass, what_ + "." + path);
                return true;
            }
            case Kind::RectOffset: {
                int32_t vals[4] = {};
                if (!r_.bytes(vals, sizeof vals)) return fail(path, "ran past the end of RectOffset");
                Il2CppObject* ro = *reinterpret_cast<Il2CppObject**>(slot);
                if (!ro) ro = il2cpp::il2cpp_object_new(ti.klass);
                if (!ro) return fail(path, "cannot create UnityEngine.RectOffset");
                if (FieldInfo* ptr_f = find_field_hier(ti.klass, "m_Ptr")) {
                    auto* rb = reinterpret_cast<uint8_t*>(ro);
                    size_t ptr_off = il2cpp::il2cpp_field_get_offset(ptr_f);
                    intptr_t ptr = 0;
                    std::memcpy(&ptr, rb + ptr_off, sizeof ptr);
                    NativeRectOffset* n = rect_offset_from_ptr(ptr);
                    if (n) {
                        n->left = vals[0];
                        n->right = vals[1];
                        n->top = vals[2];
                        n->bottom = vals[3];
                    } else {
                        n = create_rect_offset(vals[0], vals[1], vals[2], vals[3]);
                        intptr_t np = reinterpret_cast<intptr_t>(n);
                        std::memcpy(rb + ptr_off, &np, sizeof np);
                    }
                    if (FieldInfo* src_f = find_field_hier(ti.klass, "m_SourceStyle"))
                        managed::store_ref(ro, rb + il2cpp::il2cpp_field_get_offset(src_f), nullptr);
                }
                managed::store_ref(holder, slot, ro);
                if (text) *text = "RectOffset{" + std::to_string(vals[0]) + "," + std::to_string(vals[1]) + "," +
                                  std::to_string(vals[2]) + "," + std::to_string(vals[3]) + "}";
                return true;
            }
            case Kind::AnimationCurve: {
                int32_t count = r_.i32();
                if (!r_.ok() || count < 0 || count > (1 << 20))
                    return fail(path, "bad AnimationCurve key count " + std::to_string(count));
                // Unity 2018+ Keyframe: time, value, inSlope, outSlope (4 floats), weightedMode (int32),
                // inWeight, outWeight (2 floats) = 28 bytes per keyframe.
                const size_t key_bytes = size_t(count) * sizeof(NativeKeyframe);
                if (r_.pos() + key_bytes + 12u > r_.size())
                    return fail(path, "ran past the end of AnimationCurve");
                std::vector<NativeKeyframe> keys(static_cast<size_t>(count));
                if (count > 0 && !r_.bytes(keys.data(), key_bytes))
                    return fail(path, "ran past the end of AnimationCurve");
                const int32_t pre_inf = r_.i32();
                const int32_t post_inf = r_.i32();
                const int32_t rot_order = r_.i32();
                if (!r_.ok()) return fail(path, "ran past the end of AnimationCurve");
                const int32_t pre_wrap = serialized_infinity_to_wrap_mode(pre_inf);
                const int32_t post_wrap = serialized_infinity_to_wrap_mode(post_inf);

                Il2CppObject* curve = *reinterpret_cast<Il2CppObject**>(slot);
                if (!curve) curve = il2cpp::il2cpp_object_new(ti.klass);
                if (!curve) return fail(path, "cannot create UnityEngine.AnimationCurve");
                if (FieldInfo* ptr_f = find_field_hier(ti.klass, "m_Ptr")) {
                    auto* cb = reinterpret_cast<uint8_t*>(curve);
                    size_t ptr_off = il2cpp::il2cpp_field_get_offset(ptr_f);
                    intptr_t ptr = 0;
                    std::memcpy(&ptr, cb + ptr_off, sizeof ptr);
                    if (std::shared_ptr<NativeAnimationCurve> held = acquire_animation_curve(ptr)) {
                        NativeAnimationCurve* nc = held.get();
                        std::lock_guard<std::mutex> lock(nc->mutex);
                        nc->keys = std::move(keys);
                        nc->pre_wrap_mode = pre_wrap;
                        nc->post_wrap_mode = post_wrap;
                        nc->rotation_order = rot_order;
                    } else {
                        NativeAnimationCurve* nc =
                            create_animation_curve(keys.data(), keys.size(), pre_wrap, post_wrap, rot_order);
                        intptr_t np = reinterpret_cast<intptr_t>(nc);
                        std::memcpy(cb + ptr_off, &np, sizeof np);
                        if (FieldInfo* clean_f = find_field_hier(ti.klass, "m_RequiresNativeCleanup")) {
                            uint8_t one = 1;
                            std::memcpy(cb + il2cpp::il2cpp_field_get_offset(clean_f), &one, 1);
                        }
                    }
                }
                managed::store_ref(holder, slot, curve);
                if (text) *text = "AnimationCurve[" + std::to_string(count) + "]";
                return true;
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
    call_after_deserialize(obj, klass, what);
    return res;
}

namespace {

class Cloner {
public:
    explicit Cloner(const std::unordered_map<Object*, Object*>& remap) : remap_(remap) {}

    void clone_fields(Il2CppClass* klass, uint8_t* src_base, uint8_t* dst_base, Il2CppObject* dst_holder, int depth) {
        for (const FieldPlan& f : plan_of(klass)) {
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
                std::memcpy(dst_slot, src_slot, size_t(ti.size));
                return;
            case Kind::String: {
                Il2CppObject* s = *reinterpret_cast<Il2CppObject**>(src_slot);
                managed::store_ref(dst_holder, dst_slot, s);
                return;
            }
            case Kind::ObjectRef: {
                Il2CppObject* ref = *reinterpret_cast<Il2CppObject**>(src_slot);
                if (ref) {
                    if (Object* nat = object_from_ptr(managed::cached_ptr(ref))) {
                        auto it = remap_.find(nat);
                        if (it != remap_.end())
                            ref = (it->second && !it->second->is_destroyed()) ? managed::wrapper_of(it->second) : nullptr;
                    }
                }
                managed::store_ref(dst_holder, dst_slot, ref);
                return;
            }
            case Kind::Struct: {
                if (depth >= kMaxDepth) return;
                clone_fields(ti.klass, src_slot - g.object_header, dst_slot - g.object_header, dst_holder, depth + 1);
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
                call_before_serialize(src_obj, ck, "Instantiate");
                Il2CppObject* dst_obj = il2cpp::il2cpp_object_new(ck);
                if (!dst_obj) return;
                if (const MethodInfo* ctor = il2cpp::il2cpp_class_get_method_from_name(ck, ".ctor", 0))
                    managed::invoke(ctor, dst_obj, nullptr, "Instantiate.clone .ctor");
                managed::store_ref(dst_holder, dst_slot, dst_obj);
                clone_fields(ck, reinterpret_cast<uint8_t*>(src_obj), reinterpret_cast<uint8_t*>(dst_obj), dst_obj,
                             depth + 1);
                call_after_deserialize(dst_obj, ck, "Instantiate");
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
                clone_elements(ti.elem, src_arr, dst_arr, len, depth);
                managed::store_ref(dst_holder, dst_slot, reinterpret_cast<Il2CppObject*>(dst_arr));
                return;
            }
            case Kind::List: {
                Il2CppObject* src_list = *reinterpret_cast<Il2CppObject**>(src_slot);
                if (!src_list) {
                    managed::store_ref(dst_holder, dst_slot, nullptr);
                    return;
                }
                FieldInfo* items_f = il2cpp::il2cpp_class_get_field_from_name(ti.klass, "_items");
                FieldInfo* size_f = il2cpp::il2cpp_class_get_field_from_name(ti.klass, "_size");
                if (!items_f || !size_f) return;
                uint8_t* sb = reinterpret_cast<uint8_t*>(src_list);
                Il2CppArray* src_arr = *reinterpret_cast<Il2CppArray**>(sb + il2cpp::il2cpp_field_get_offset(items_f));
                int32_t count = 0;
                std::memcpy(&count, sb + il2cpp::il2cpp_field_get_offset(size_f), sizeof count);
                if (count < 0) count = 0;
                Il2CppObject* dst_list = il2cpp::il2cpp_object_new(ti.klass);
                if (!dst_list) return;
                if (const MethodInfo* ctor = il2cpp::il2cpp_class_get_method_from_name(ti.klass, ".ctor", 0))
                    managed::invoke(ctor, dst_list, nullptr, "Instantiate.clone List .ctor");
                Il2CppArray* dst_arr = il2cpp::il2cpp_array_new(ti.elem, uintptr_t(count));
                if (src_arr && dst_arr && count > 0) {
                    uintptr_t src_len = il2cpp::il2cpp_array_length(src_arr);
                    uintptr_t n = uintptr_t(count) < src_len ? uintptr_t(count) : src_len;
                    clone_elements(ti.elem, src_arr, dst_arr, n, depth);
                }
                uint8_t* db = reinterpret_cast<uint8_t*>(dst_list);
                managed::store_ref(dst_list, db + il2cpp::il2cpp_field_get_offset(items_f),
                                   reinterpret_cast<Il2CppObject*>(dst_arr));
                std::memcpy(db + il2cpp::il2cpp_field_get_offset(size_f), &count, sizeof count);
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
                if (FieldInfo* ptr_f = find_field_hier(ti.klass, "m_Ptr")) {
                    size_t ptr_off = il2cpp::il2cpp_field_get_offset(ptr_f);
                    intptr_t sp = 0;
                    std::memcpy(&sp, reinterpret_cast<const uint8_t*>(src_ro) + ptr_off, sizeof sp);
                    NativeRectOffset* sn = rect_offset_from_ptr(sp);
                    NativeRectOffset* dn =
                        sn ? create_rect_offset(sn->left, sn->right, sn->top, sn->bottom) : create_rect_offset();
                    intptr_t dp = reinterpret_cast<intptr_t>(dn);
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
                if (FieldInfo* ptr_f = find_field_hier(ti.klass, "m_Ptr")) {
                    size_t ptr_off = il2cpp::il2cpp_field_get_offset(ptr_f);
                    intptr_t sp = 0;
                    std::memcpy(&sp, reinterpret_cast<const uint8_t*>(src_c) + ptr_off, sizeof sp);
                    NativeAnimationCurve* dn = nullptr;
                    if (auto sn = acquire_animation_curve(sp)) {
                        std::lock_guard<std::mutex> lock(sn->mutex);
                        dn = create_animation_curve(sn->keys.data(), sn->keys.size(), sn->pre_wrap_mode,
                                                    sn->post_wrap_mode, sn->rotation_order);
                    } else {
                        dn = create_animation_curve();
                    }
                    intptr_t dp = reinterpret_cast<intptr_t>(dn);
                    auto* db = reinterpret_cast<uint8_t*>(dst_c);
                    std::memcpy(db + ptr_off, &dp, sizeof dp);
                    if (FieldInfo* clean_f = find_field_hier(ti.klass, "m_RequiresNativeCleanup")) {
                        uint8_t one = 1;
                        std::memcpy(db + il2cpp::il2cpp_field_get_offset(clean_f), &one, 1);
                    }
                }
                managed::store_ref(dst_holder, dst_slot, dst_c);
                return;
            }
            case Kind::Unsupported: {
                if (ti.klass && !il2cpp::il2cpp_class_is_valuetype(ti.klass)) {
                    Il2CppObject* s = *reinterpret_cast<Il2CppObject**>(src_slot);
                    if (s) managed::store_ref(dst_holder, dst_slot, s);
                }
                return;
            }
        }
    }

    void clone_elements(Il2CppClass* elem, Il2CppArray* src_arr, Il2CppArray* dst_arr, uintptr_t count, int depth) {
        TypeInfo et = classify_class(elem, true);
        auto* sdata = static_cast<uint8_t*>(managed::array_data(src_arr));
        auto* ddata = static_cast<uint8_t*>(managed::array_data(dst_arr));
        int stride = il2cpp::il2cpp_class_array_element_size(elem);
        if (et.kind == Kind::Primitive || et.kind == Kind::PlainStruct) {
            if (stride == et.size) std::memcpy(ddata, sdata, size_t(count) * size_t(stride));
            return;
        }
        auto* holder = reinterpret_cast<Il2CppObject*>(dst_arr);
        for (uintptr_t i = 0; i < count; i++) {
            clone_value(et, sdata + size_t(i) * size_t(stride), ddata + size_t(i) * size_t(stride), holder, depth);
        }
    }

    const std::unordered_map<Object*, Object*>& remap_;
};

}  // namespace

void clone_managed_fields(Il2CppObject* src, Il2CppObject* dst, Il2CppClass* klass,
                          const std::unordered_map<Object*, Object*>& remap) {
    if (!src || !dst || !klass) return;
    init_globals();
    call_before_serialize(src, klass, "Instantiate");
    // OnBeforeSerialize may have destroyed src or dst; skip cloning if either native object is gone.
    if (managed::classes.object && managed::is_subclass(klass, managed::classes.object)) {
        if (!object_from_ptr(managed::cached_ptr(src)) || !object_from_ptr(managed::cached_ptr(dst))) return;
    }
    Cloner cloner(remap);
    cloner.clone_fields(klass, reinterpret_cast<uint8_t*>(src), reinterpret_cast<uint8_t*>(dst), dst, 0);
    if (managed::classes.object && managed::is_subclass(klass, managed::classes.object)) {
        if (!object_from_ptr(managed::cached_ptr(dst))) return;
    }
    call_after_deserialize(dst, klass, "Instantiate");
}

namespace {

struct RefScanner {
    static constexpr int kMaxDepth = 16;
    std::unordered_set<Il2CppObject*> visited;
    std::unordered_set<Object*>& out;

    explicit RefScanner(std::unordered_set<Object*>& o) : out(o) {}

    void scan_object(Il2CppObject* obj, int depth) {
        if (!obj || depth > kMaxDepth) return;
        if (!visited.insert(obj).second) return;
        Il2CppClass* klass = il2cpp::il2cpp_object_get_class(obj);
        if (!klass) return;
        if (managed::classes.object && managed::is_subclass(klass, managed::classes.object)) {
            if (Object* nat = object_from_ptr(managed::cached_ptr(obj))) out.insert(nat);
        }
        const Il2CppType* kt = il2cpp::il2cpp_class_get_type(klass);
        if (kt && il2cpp::il2cpp_type_get_type(kt) == IL2CPP_TYPE_SZARRAY) {
            scan_array(reinterpret_cast<Il2CppArray*>(obj), il2cpp::il2cpp_class_get_element_class(klass), depth);
            return;
        }
        scan_fields(klass, reinterpret_cast<const uint8_t*>(obj), depth);
    }

    void scan_array(Il2CppArray* arr, Il2CppClass* elem, int depth) {
        if (!arr || !elem || depth > kMaxDepth) return;
        const Il2CppType* et = il2cpp::il2cpp_class_get_type(elem);
        if (!et) return;
        const int tc = il2cpp::il2cpp_type_get_type(et);
        if (tc >= IL2CPP_TYPE_BOOLEAN && tc <= IL2CPP_TYPE_R8) return;
        if (tc == IL2CPP_TYPE_STRING || tc == IL2CPP_TYPE_I || tc == IL2CPP_TYPE_U || tc == IL2CPP_TYPE_PTR) return;
        const uintptr_t len = il2cpp::il2cpp_array_length(arr);
        if (len == 0) return;
        const auto* data = static_cast<const uint8_t*>(managed::array_data(arr));
        if (!data) return;
        if (!il2cpp::il2cpp_class_is_valuetype(elem)) {
            auto* const* slots = reinterpret_cast<Il2CppObject* const*>(data);
            for (uintptr_t i = 0; i < len; i++)
                if (slots[i]) scan_object(slots[i], depth + 1);
            return;
        }
        if (il2cpp::il2cpp_class_is_enum(elem)) return;
        const int stride = il2cpp::il2cpp_class_array_element_size(elem);
        if (stride <= 0) return;
        for (uintptr_t i = 0; i < len; i++)
            scan_fields(elem, data + size_t(i) * size_t(stride) - g.object_header, depth + 1);
    }

    void scan_fields(Il2CppClass* klass, const uint8_t* base, int depth) {
        if (!klass || depth > kMaxDepth) return;
        for (Il2CppClass* k = klass; k; k = il2cpp::il2cpp_class_get_parent(k)) {
            if (k == managed::classes.object || k == managed::classes.mono_behaviour ||
                k == managed::classes.behaviour || k == managed::classes.component ||
                k == managed::classes.scriptable_object)
                break;
            const char* ns = il2cpp::il2cpp_class_get_namespace(k);
            const char* name = il2cpp::il2cpp_class_get_name(k);
            if (ns && std::strcmp(ns, "System") == 0 && name &&
                (std::strcmp(name, "Object") == 0 || std::strcmp(name, "ValueType") == 0 ||
                 std::strcmp(name, "String") == 0 || std::strcmp(name, "Delegate") == 0 ||
                 std::strcmp(name, "MulticastDelegate") == 0))
                break;
            void* iter = nullptr;
            while (FieldInfo* f = il2cpp::il2cpp_class_get_fields(k, &iter)) {
                if (il2cpp::il2cpp_field_get_flags(f) & kFieldStatic) continue;
                const Il2CppType* ft = il2cpp::il2cpp_field_get_type(f);
                if (!ft) continue;
                const int tc = il2cpp::il2cpp_type_get_type(ft);
                if ((tc >= IL2CPP_TYPE_BOOLEAN && tc <= IL2CPP_TYPE_R8) || tc == IL2CPP_TYPE_STRING ||
                    tc == IL2CPP_TYPE_I || tc == IL2CPP_TYPE_U || tc == IL2CPP_TYPE_PTR)
                    continue;
                Il2CppClass* fk = il2cpp::il2cpp_class_from_type(ft);
                if (!fk) continue;
                const uint8_t* slot = base + il2cpp::il2cpp_field_get_offset(f);
                if (tc == IL2CPP_TYPE_SZARRAY) {
                    Il2CppArray* arr = *reinterpret_cast<Il2CppArray* const*>(slot);
                    if (arr && visited.insert(reinterpret_cast<Il2CppObject*>(arr)).second)
                        scan_array(arr, il2cpp::il2cpp_class_get_element_class(fk), depth + 1);
                } else if (!il2cpp::il2cpp_class_is_valuetype(fk)) {
                    Il2CppObject* ref = *reinterpret_cast<Il2CppObject* const*>(slot);
                    if (ref) scan_object(ref, depth + 1);
                } else if (!il2cpp::il2cpp_class_is_enum(fk)) {
                    scan_fields(fk, slot - g.object_header, depth + 1);
                }
            }
        }
    }
};

}  // namespace

void collect_managed_object_refs(Il2CppObject* obj, std::unordered_set<Object*>& out) {
    if (!obj) return;
    init_globals();
    RefScanner scanner(out);
    scanner.scan_object(obj, 0);
}

}  // namespace radical::assets
