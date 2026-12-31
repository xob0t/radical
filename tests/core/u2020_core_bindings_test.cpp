// Headless unit tests for Unity 2020.3 Core / App / Input / Screen / Audio / UI icalls:
// - SceneUtility.GetScenePathByBuildIndex
// - ColorUtility.DoTryParseHtmlColor (#RGB, #RGBA, #RRGGBB, #RRGGBBAA, named colors, invalid)
// - GeometryUtility.{Internal_ExtractPlanes_Injected, TestPlanesAABB_Injected}
// - Matrix4x4.IsIdentity_Injected, Bounds.SqrDistance_Injected, Hash128.Hash128ToStringImpl_Injected
// - NoAllocHelpers.Internal_ResizeList (value and reference Lists, grow/shrink, _version bump)
// - UnsafeUtility.{IsBlittable, SizeOf}
// - Direct Unity 2020 wrappers: AnimationCurve, PlayableDirector, Component.GetComponent(string),
//   SystemInfo, Canvas, GameObject.isStaticBatchable, AudioSource.Pause/UnPause/GetSpectrumDataHelper,
//   AudioListener.GetSpectrumDataHelper, AudioSettings, Screen, ScalableBufferManager, XRSettings,
//   Input, Time, Application, QualitySettings, Debug, UnityLogWriter, TextMesh, MonoBehaviour,
//   ProfilerUnsafeUtility, UISystemProfilerApi.
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "audio/audio.h"
#include "audio/mixer.h"
#include "bindings/managed_list.h"
#include "bindings/marshal.h"
#include "core/animation_curve.h"
#include "core/math.h"
#include "core/object.h"
#include "player/director.h"
#include "player/player.h"
#include "render/matrix.h"
#include "render/sprite.h"
#include "render/ui.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "test_assert.h"
#include "test_env.h"
#include "test_runner.h"

namespace radical::bindings {
void set_build_scenes_for_test(const std::vector<std::string>* scenes);
}

namespace {

using namespace radical;
using namespace radical::render;
using radical::test::expect;
using radical::test::expect_eq;
using radical::test::expect_near;
using radical::test::test_icall;

struct Color32 {
    uint8_t r, g, b, a;
};
struct Hash128 {
    uint64_t u64_0, u64_1;
};
struct Plane {
    Vector3 normal;
    float distance;
};

struct FakeClass;
struct FakeField;

struct FakeType {
    int type_enum = IL2CPP_TYPE_CLASS;
    FakeClass* klass = nullptr;
};

struct FakeField {
    std::string name;
    FakeType type;
    size_t offset = 0;
    int flags = kFieldPublic;
};

struct FakeClass {
    std::string ns;
    std::string name;
    FakeClass* parent = nullptr;
    FakeClass* element = nullptr;
    FakeType self_type;
    bool is_valuetype = false;
    bool is_enum = false;
    bool is_generic = false;
    int32_t value_size = 0;
    int32_t array_elem_size = int32_t(sizeof(void*));
    std::vector<FakeField> fields;
};

// Fake UnityEngine.Object wrapper with m_CachedPtr at offset 0 (matching managed::cached_ptr default).
struct FakeWrapper {
    intptr_t cached_ptr = 0;
    FakeClass* klass = nullptr;
    intptr_t m_ptr = 0;
};

struct FakeString {
    std::vector<uint16_t> chars;
};

struct FakeArray {
    FakeClass* elem = nullptr;
    uint32_t length = 0;
    std::vector<uint8_t> data;
};

struct FakeList {
    FakeClass* klass = nullptr;
    Il2CppArray* items = nullptr;
    int32_t size = 0;
    int32_t version = 0;
};

std::vector<std::unique_ptr<FakeString>> g_strings;
std::vector<std::unique_ptr<FakeArray>> g_arrays;
std::vector<std::unique_ptr<FakeWrapper>> g_wrappers;

FakeClass g_cls_string, g_cls_object, g_cls_int32, g_cls_float, g_cls_bool, g_cls_char, g_cls_enum;
FakeClass g_cls_vec3, g_cls_bad_struct, g_cls_bool_struct, g_cls_nested_blittable, g_cls_empty_struct;
FakeClass g_cls_curve, g_cls_rtdesc;
FakeClass g_cls_int_array, g_cls_obj_array, g_cls_int_list, g_cls_obj_list;
FakeClass g_cls_vec2, g_cls_vec2_array, g_cls_vec2_list;
FakeField g_curve_m_ptr_field;

Il2CppString* make_str(const std::string& utf8) {
    auto s = std::make_unique<FakeString>();
    std::u16string u16 = managed::utf8_to_utf16(utf8);
    s->chars.assign(u16.begin(), u16.end());
    Il2CppString* p = reinterpret_cast<Il2CppString*>(s.get());
    g_strings.push_back(std::move(s));
    return p;
}

std::string read_str(Il2CppString* s) {
    if (!s) return "<null>";
    return managed::to_utf8(s);
}

Il2CppArray* make_array(FakeClass* elem, uint32_t len) {
    auto a = std::make_unique<FakeArray>();
    a->elem = elem;
    a->length = len;
    const size_t esz = elem ? size_t(std::max<int32_t>(1, elem->array_elem_size)) : sizeof(void*);
    a->data.assign(len * esz, 0);
    Il2CppArray* p = reinterpret_cast<Il2CppArray*>(a.get());
    g_arrays.push_back(std::move(a));
    return p;
}

Il2CppObject* make_wrapper(Object* native, FakeClass* k = &g_cls_object) {
    auto w = std::make_unique<FakeWrapper>();
    w->klass = k;
    Il2CppObject* obj = reinterpret_cast<Il2CppObject*>(w.get());
    if (native) managed::bind_wrapper(native, obj);
    g_wrappers.push_back(std::move(w));
    return obj;
}

void setup_fake_il2cpp() {
    auto init_cls = [](FakeClass& c, const char* ns, const char* name, int te, bool vt, int32_t vsz) {
        c = FakeClass{};
        c.ns = ns;
        c.name = name;
        c.self_type = FakeType{te, &c};
        c.is_valuetype = vt;
        c.value_size = vsz;
        c.array_elem_size = vt ? vsz : int32_t(sizeof(void*));
    };

    init_cls(g_cls_object, "System", "Object", IL2CPP_TYPE_OBJECT, false, 0);
    init_cls(g_cls_string, "System", "String", IL2CPP_TYPE_STRING, false, 0);
    init_cls(g_cls_int32, "System", "Int32", IL2CPP_TYPE_I4, true, 4);
    init_cls(g_cls_float, "System", "Single", IL2CPP_TYPE_R4, true, 4);
    init_cls(g_cls_bool, "System", "Boolean", IL2CPP_TYPE_BOOLEAN, true, 1);
    init_cls(g_cls_char, "System", "Char", IL2CPP_TYPE_CHAR, true, 2);
    init_cls(g_cls_enum, "Test", "MyEnum", IL2CPP_TYPE_VALUETYPE, true, 4);
    g_cls_enum.is_enum = true;

    init_cls(g_cls_vec3, "UnityEngine", "Vector3", IL2CPP_TYPE_VALUETYPE, true, 12);
    g_cls_vec3.fields = {
        {"x", g_cls_float.self_type, 0, kFieldPublic},
        {"y", g_cls_float.self_type, 4, kFieldPublic},
        {"z", g_cls_float.self_type, 8, kFieldPublic},
    };

    init_cls(g_cls_nested_blittable, "Test", "NestedBlittable", IL2CPP_TYPE_VALUETYPE, true, 16);
    g_cls_nested_blittable.fields = {
        {"v", g_cls_vec3.self_type, 0, kFieldPublic},
        {"tag", g_cls_int32.self_type, 12, kFieldPublic},
        {"StaticRef", g_cls_string.self_type, 0, kFieldPublic | kFieldStatic},
    };

    init_cls(g_cls_bad_struct, "Test", "ManagedStruct", IL2CPP_TYPE_VALUETYPE, true, 16);
    g_cls_bad_struct.fields = {
        {"x", g_cls_int32.self_type, 0, kFieldPublic},
        {"s", g_cls_string.self_type, 8, kFieldPublic},
    };

    init_cls(g_cls_bool_struct, "Test", "BoolStruct", IL2CPP_TYPE_VALUETYPE, true, 4);
    g_cls_bool_struct.fields = {
        {"flag", g_cls_bool.self_type, 0, kFieldPublic},
    };

    init_cls(g_cls_empty_struct, "Test", "EmptyStruct", IL2CPP_TYPE_VALUETYPE, true, 1);

    init_cls(g_cls_curve, "UnityEngine", "AnimationCurve", IL2CPP_TYPE_CLASS, false, 0);
    g_curve_m_ptr_field = FakeField{"m_Ptr", FakeType{IL2CPP_TYPE_I, nullptr}, offsetof(FakeWrapper, m_ptr), kFieldPublic};
    g_cls_curve.fields = {g_curve_m_ptr_field};

    init_cls(g_cls_rtdesc, "UnityEngine", "RenderTextureDescriptor", IL2CPP_TYPE_VALUETYPE, true, 52);

    init_cls(g_cls_int_array, "System", "Int32[]", IL2CPP_TYPE_SZARRAY, false, 0);
    g_cls_int_array.element = &g_cls_int32;

    init_cls(g_cls_obj_array, "System", "Object[]", IL2CPP_TYPE_SZARRAY, false, 0);
    g_cls_obj_array.element = &g_cls_object;

    init_cls(g_cls_int_list, "System.Collections.Generic", "List`1<Int32>", IL2CPP_TYPE_CLASS, false, 0);
    g_cls_int_list.fields = {
        {"_items", g_cls_int_array.self_type, offsetof(FakeList, items), kFieldPublic},
        {"_size", g_cls_int32.self_type, offsetof(FakeList, size), kFieldPublic},
        {"_version", g_cls_int32.self_type, offsetof(FakeList, version), kFieldPublic},
    };

    init_cls(g_cls_vec2, "UnityEngine", "Vector2", IL2CPP_TYPE_VALUETYPE, true, sizeof(Vector2));
    init_cls(g_cls_vec2_array, "UnityEngine", "Vector2[]", IL2CPP_TYPE_SZARRAY, false, 0);
    g_cls_vec2_array.element = &g_cls_vec2;
    init_cls(g_cls_vec2_list, "System.Collections.Generic", "List`1<Vector2>", IL2CPP_TYPE_CLASS, false, 0);
    g_cls_vec2_list.fields = g_cls_int_list.fields;
    g_cls_vec2_list.fields[0].type = g_cls_vec2_array.self_type;

    init_cls(g_cls_obj_list, "System.Collections.Generic", "List`1<Object>", IL2CPP_TYPE_CLASS, false, 0);
    g_cls_obj_list.fields = {
        {"_items", g_cls_obj_array.self_type, offsetof(FakeList, items), kFieldPublic},
        {"_size", g_cls_int32.self_type, offsetof(FakeList, size), kFieldPublic},
        {"_version", g_cls_int32.self_type, offsetof(FakeList, version), kFieldPublic},
    };

    il2cpp::il2cpp_gc_alloc_fixed = [](size_t n) { return std::calloc(1, n); };
    il2cpp::il2cpp_gc_wbarrier_set_field = [](Il2CppObject*, void** slot, void* value) { *slot = value; };
    il2cpp::il2cpp_string_new = [](const char* s) { return make_str(s ? s : ""); };
    il2cpp::il2cpp_string_new_len = [](const char* s, uint32_t len) {
        return make_str(s && len ? std::string(s, len) : std::string());
    };
    il2cpp::il2cpp_string_chars = [](Il2CppString* s) -> Il2CppChar* {
        auto* fs = reinterpret_cast<FakeString*>(s);
        return fs && !fs->chars.empty() ? fs->chars.data() : nullptr;
    };
    il2cpp::il2cpp_string_length = [](Il2CppString* s) -> int32_t {
        auto* fs = reinterpret_cast<FakeString*>(s);
        return fs ? int32_t(fs->chars.size()) : 0;
    };
    il2cpp::il2cpp_array_new = [](Il2CppClass* elem, uintptr_t len) {
        return make_array(reinterpret_cast<FakeClass*>(elem), uint32_t(len));
    };
    il2cpp::il2cpp_array_length = [](Il2CppArray* arr) -> uint32_t {
        auto* fa = reinterpret_cast<FakeArray*>(arr);
        return fa ? fa->length : 0;
    };
    il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* arr) -> void* {
        auto* fa = reinterpret_cast<FakeArray*>(arr);
        return (fa && !fa->data.empty()) ? fa->data.data() : nullptr;
    };
    il2cpp::il2cpp_object_get_class = [](Il2CppObject* obj) -> Il2CppClass* {
        if (!obj) return nullptr;
        // Both FakeWrapper and FakeList store FakeClass* — distinguish via known pointers.
        auto* fl = reinterpret_cast<FakeList*>(obj);
        if (fl->klass == &g_cls_int_list || fl->klass == &g_cls_obj_list || fl->klass == &g_cls_vec2_list)
            return reinterpret_cast<Il2CppClass*>(fl->klass);
        auto* fw = reinterpret_cast<FakeWrapper*>(obj);
        return reinterpret_cast<Il2CppClass*>(fw->klass);
    };
    il2cpp::il2cpp_class_from_system_type = [](Il2CppReflectionType* t) -> Il2CppClass* {
        return reinterpret_cast<Il2CppClass*>(t);
    };
    il2cpp::il2cpp_class_get_parent = [](Il2CppClass* k) -> Il2CppClass* {
        auto* fc = reinterpret_cast<FakeClass*>(k);
        return fc ? reinterpret_cast<Il2CppClass*>(fc->parent) : nullptr;
    };
    il2cpp::il2cpp_class_get_type = [](Il2CppClass* k) -> const Il2CppType* {
        auto* fc = reinterpret_cast<FakeClass*>(k);
        return fc ? reinterpret_cast<const Il2CppType*>(&fc->self_type) : nullptr;
    };
    il2cpp::il2cpp_class_from_type = [](const Il2CppType* t) -> Il2CppClass* {
        auto* ft = reinterpret_cast<const FakeType*>(t);
        return ft ? reinterpret_cast<Il2CppClass*>(ft->klass) : nullptr;
    };
    il2cpp::il2cpp_class_get_element_class = [](Il2CppClass* k) -> Il2CppClass* {
        auto* fc = reinterpret_cast<FakeClass*>(k);
        return fc ? reinterpret_cast<Il2CppClass*>(fc->element) : nullptr;
    };
    il2cpp::il2cpp_class_is_valuetype = [](const Il2CppClass* k) -> bool {
        auto* fc = reinterpret_cast<const FakeClass*>(k);
        return fc && fc->is_valuetype;
    };
    il2cpp::il2cpp_class_is_enum = [](const Il2CppClass* k) -> bool {
        auto* fc = reinterpret_cast<const FakeClass*>(k);
        return fc && fc->is_enum;
    };
    il2cpp::il2cpp_class_is_generic = [](const Il2CppClass* k) -> bool {
        auto* fc = reinterpret_cast<const FakeClass*>(k);
        return fc && fc->is_generic;
    };
    il2cpp::il2cpp_class_value_size = [](Il2CppClass* k, uint32_t*) -> int32_t {
        auto* fc = reinterpret_cast<FakeClass*>(k);
        return fc ? fc->value_size : 0;
    };
    il2cpp::il2cpp_class_array_element_size = [](const Il2CppClass* k) -> int {
        auto* fc = reinterpret_cast<const FakeClass*>(k);
        return fc ? fc->array_elem_size : int(sizeof(void*));
    };
    il2cpp::il2cpp_class_get_name = [](Il2CppClass* k) -> const char* {
        auto* fc = reinterpret_cast<FakeClass*>(k);
        return fc ? fc->name.c_str() : "";
    };
    il2cpp::il2cpp_class_get_namespace = [](Il2CppClass* k) -> const char* {
        auto* fc = reinterpret_cast<FakeClass*>(k);
        return fc ? fc->ns.c_str() : "";
    };
    il2cpp::il2cpp_class_get_field_from_name = [](Il2CppClass* k, const char* name) -> FieldInfo* {
        auto* fc = reinterpret_cast<FakeClass*>(k);
        if (!fc || !name) return nullptr;
        for (auto& f : fc->fields)
            if (f.name == name) return reinterpret_cast<FieldInfo*>(&f);
        return nullptr;
    };
    il2cpp::il2cpp_class_get_fields = [](Il2CppClass* k, void** iter) -> FieldInfo* {
        auto* fc = reinterpret_cast<FakeClass*>(k);
        if (!fc || !iter) return nullptr;
        uintptr_t idx = reinterpret_cast<uintptr_t>(*iter);
        if (idx >= fc->fields.size()) return nullptr;
        *iter = reinterpret_cast<void*>(idx + 1);
        return reinterpret_cast<FieldInfo*>(&fc->fields[idx]);
    };
    il2cpp::il2cpp_field_get_offset = [](FieldInfo* f) -> size_t {
        return f ? reinterpret_cast<FakeField*>(f)->offset : 0;
    };
    il2cpp::il2cpp_field_get_flags = [](FieldInfo* f) -> int {
        return f ? reinterpret_cast<FakeField*>(f)->flags : 0;
    };
    il2cpp::il2cpp_field_get_type = [](FieldInfo* f) -> const Il2CppType* {
        return f ? reinterpret_cast<const Il2CppType*>(&reinterpret_cast<FakeField*>(f)->type) : nullptr;
    };
    il2cpp::il2cpp_field_get_value = [](Il2CppObject* obj, FieldInfo* f, void* out) {
        if (!obj || !f || !out) return;
        auto* ff = reinterpret_cast<FakeField*>(f);
        if (ff->name == "m_Ptr") {
            intptr_t v = reinterpret_cast<FakeWrapper*>(obj)->m_ptr;
            std::memcpy(out, &v, sizeof v);
        }
    };
    il2cpp::il2cpp_type_get_type = [](const Il2CppType* t) -> int {
        return t ? reinterpret_cast<const FakeType*>(t)->type_enum : IL2CPP_TYPE_VOID;
    };
    il2cpp::il2cpp_domain_get = []() -> Il2CppDomain* { return nullptr; };
    il2cpp::il2cpp_domain_get_assemblies = [](const Il2CppDomain*, size_t* count) {
        static const Il2CppAssembly* asm0 = nullptr;
        *count = 1;
        return &asm0;
    };
    il2cpp::il2cpp_assembly_get_image = [](const Il2CppAssembly*) -> const Il2CppImage* { return nullptr; };
    il2cpp::il2cpp_image_get_name = [](const Il2CppImage*) { return "UnityEngine"; };
    il2cpp::il2cpp_class_from_name = [](const Il2CppImage*, const char* ns, const char* name) -> Il2CppClass* {
        if (!ns || !name) return nullptr;
        if (!std::strcmp(ns, "System") && !std::strcmp(name, "String"))
            return reinterpret_cast<Il2CppClass*>(&g_cls_string);
        if (!std::strcmp(ns, "UnityEngine") && !std::strcmp(name, "RenderTextureDescriptor"))
            return reinterpret_cast<Il2CppClass*>(&g_cls_rtdesc);
        return nullptr;
    };
    bindings::detail::reset_list_layout_cache_for_test();
}

void test_scene_utility() {
    auto get_path = test_icall<Il2CppString* (*)(int32_t)>(
        "UnityEngine.SceneManagement.SceneUtility::GetScenePathByBuildIndex(System.Int32)");
    const std::vector<std::string> scenes = {
        "Assets/Scenes/Intro.unity",
        "Assets/Scenes/Level1.unity",
        "Assets/Scenes/Level2.unity",
    };
    bindings::set_build_scenes_for_test(&scenes);
    expect_eq(read_str(get_path(0)), std::string("Assets/Scenes/Intro.unity"), "SceneUtility build index 0");
    expect_eq(read_str(get_path(1)), std::string("Assets/Scenes/Level1.unity"), "SceneUtility build index 1");
    expect_eq(read_str(get_path(2)), std::string("Assets/Scenes/Level2.unity"), "SceneUtility build index 2");
    expect_eq(read_str(get_path(-1)), std::string(""), "SceneUtility negative index returns empty");
    expect_eq(read_str(get_path(3)), std::string(""), "SceneUtility out-of-range index returns empty");
    bindings::set_build_scenes_for_test(nullptr);
    expect_eq(read_str(get_path(0)), std::string(""), "SceneUtility empty without open assets");
}

void test_color_utility() {
    auto parse = test_icall<bool (*)(Il2CppString*, Color32*)>(
        "UnityEngine.ColorUtility::DoTryParseHtmlColor(System.String,UnityEngine.Color32&)");

    auto check_ok = [&](const char* s, uint8_t r, uint8_t g, uint8_t b, uint8_t a, const char* label) {
        Color32 c{1, 2, 3, 4};
        bool ok = parse(make_str(s), &c);
        expect(ok && c.r == r && c.g == g && c.b == b && c.a == a, label);
    };
    auto check_fail = [&](Il2CppString* s, const char* label) {
        Color32 c{9, 9, 9, 9};
        bool ok = parse(s, &c);
        expect(!ok && c.r == 0 && c.g == 0 && c.b == 0 && c.a == 0, label);
    };

    check_ok("#f0a", 0xff, 0x00, 0xaa, 0xff, "ColorUtility #RGB");
    check_ok("#1234", 0x11, 0x22, 0x33, 0x44, "ColorUtility #RGBA");
    check_ok("#1a2B3c", 0x1a, 0x2b, 0x3c, 0xff, "ColorUtility #RRGGBB");
    check_ok("#1A2b3C80", 0x1a, 0x2b, 0x3c, 0x80, "ColorUtility #RRGGBBAA");
    check_ok("red", 255, 0, 0, 255, "ColorUtility named red");
    check_ok("CYAN", 0, 255, 255, 255, "ColorUtility named CYAN case-insensitive");
    check_ok("DarkBlue", 0, 0, 160, 255, "ColorUtility named DarkBlue");
    check_ok("LightBlue", 173, 216, 230, 255, "ColorUtility named LightBlue");
    check_ok("grey", 128, 128, 128, 255, "ColorUtility named grey");
    check_ok("gray", 128, 128, 128, 255, "ColorUtility named gray");
    check_ok("magenta", 255, 0, 255, 255, "ColorUtility named magenta");
    check_ok("orange", 255, 165, 0, 255, "ColorUtility named orange");
    check_ok("black", 0, 0, 0, 255, "ColorUtility named black");
    check_ok("white", 255, 255, 255, 255, "ColorUtility named white");

    check_fail(nullptr, "ColorUtility null fails");
    check_fail(make_str(""), "ColorUtility empty fails");
    check_fail(make_str("#12"), "ColorUtility #RR fails");
    check_fail(make_str("#12345"), "ColorUtility 5 hex digits fails");
    check_fail(make_str("#1234567"), "ColorUtility 7 hex digits fails");
    check_fail(make_str("#123456789"), "ColorUtility 9 hex digits fails");
    check_fail(make_str("#GGGGGG"), "ColorUtility non-hex fails");
    check_fail(make_str("notacolor"), "ColorUtility unknown name fails");
    check_fail(make_str(" #fff"), "ColorUtility leading space fails");
}

void test_math_icalls() {
    auto is_id = test_icall<bool (*)(const Matrix4*)>(
        "UnityEngine.Matrix4x4::IsIdentity_Injected(UnityEngine.Matrix4x4&)");
    Matrix4 id = Matrix4::identity();
    expect(is_id(&id), "Matrix4x4.isIdentity exact identity");
    Matrix4 off_id = id;
    off_id.at(0, 3) = 1e-3f;
    expect(!is_id(&off_id), "Matrix4x4.isIdentity non-identity is false");
    Matrix4 nan_id = id;
    nan_id.m[0] = std::numeric_limits<float>::quiet_NaN();
    expect(!is_id(&nan_id), "Matrix4x4.isIdentity NaN is false");
    Matrix4 zero{};
    expect(!is_id(&zero), "Matrix4x4.isIdentity zero matrix is false");

    auto sqr_dist = test_icall<float (*)(const bindings::Bounds*, const Vector3*)>(
        "UnityEngine.Bounds::SqrDistance_Injected(UnityEngine.Bounds&,UnityEngine.Vector3&)");
    bindings::Bounds b{{1.0f, 2.0f, 3.0f}, {2.0f, 3.0f, 4.0f}};  // [-1..3, -1..5, -1..7]
    Vector3 inside{1.5f, 0.0f, 5.0f};
    Vector3 on_face{3.0f, 2.0f, 3.0f};
    Vector3 outside_x{6.0f, 2.0f, 3.0f};      // dx = 3 -> 9
    Vector3 outside_corner{-4.0f, 9.0f, 9.0f}; // dx = 3, dy = 4, dz = 2 -> 9 + 16 + 4 = 29
    expect_near(sqr_dist(&b, &inside), 0.0f, 1e-6f, "Bounds.SqrDistance inside == 0");
    expect_near(sqr_dist(&b, &on_face), 0.0f, 1e-6f, "Bounds.SqrDistance on face == 0");
    expect_near(sqr_dist(&b, &outside_x), 9.0f, 1e-5f, "Bounds.SqrDistance single axis");
    expect_near(sqr_dist(&b, &outside_corner), 29.0f, 1e-5f, "Bounds.SqrDistance 3D corner");

    auto hash_str = test_icall<Il2CppString* (*)(const Hash128*)>(
        "UnityEngine.Hash128::Hash128ToStringImpl_Injected(UnityEngine.Hash128&)");
    Hash128 hzero{0, 0};
    expect_eq(read_str(hash_str(&hzero)), std::string("00000000000000000000000000000000"),
              "Hash128 zero -> 32 zeros");
    Hash128 hpat{};
    const uint8_t bytes[16] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef,
                               0xfe, 0xdc, 0xba, 0x98, 0x76, 0x54, 0x32, 0x10};
    std::memcpy(&hpat, bytes, sizeof bytes);
    expect_eq(read_str(hash_str(&hpat)), std::string("0123456789abcdeffedcba9876543210"),
              "Hash128 byte order lowercase hex");
}

void test_geometry_utility() {
    auto extract = test_icall<void (*)(Il2CppArray*, const Matrix4*)>(
        "UnityEngine.GeometryUtility::Internal_ExtractPlanes_Injected(UnityEngine.Plane[],UnityEngine.Matrix4x4&)");
    auto test_aabb = test_icall<bool (*)(Il2CppArray*, const bindings::Bounds*)>(
        "UnityEngine.GeometryUtility::TestPlanesAABB_Injected(UnityEngine.Plane[],UnityEngine.Bounds&)");

    FakeClass cls_plane{};
    cls_plane.is_valuetype = true;
    cls_plane.value_size = sizeof(Plane);
    cls_plane.array_elem_size = sizeof(Plane);
    Il2CppArray* planes_arr = make_array(&cls_plane, 6);

    Matrix4 proj = Matrix4::perspective(90.0f, 1.0f, 1.0f, 100.0f);
    extract(planes_arr, &proj);
    auto* planes = static_cast<Plane*>(managed::array_data(planes_arr));
    for (int i = 0; i < 6; ++i) {
        const float len = std::sqrt(planes[i].normal.x * planes[i].normal.x +
                                    planes[i].normal.y * planes[i].normal.y +
                                    planes[i].normal.z * planes[i].normal.z);
        expect_near(len, 1.0f, 1e-5f, "Extracted plane normal is unit length");
    }
    // Near plane at z = -1 with inward normal (0, 0, -1), distance = -1.
    expect_near(planes[4].normal.z, -1.0f, 1e-4f, "Near plane normal z == -1");
    expect_near(planes[4].distance, -1.0f, 1e-4f, "Near plane distance == -1");
    // Far plane at z = -100 with inward normal (0, 0, +1), distance = +100.
    expect_near(planes[5].normal.z, 1.0f, 1e-4f, "Far plane normal z == +1");
    expect_near(planes[5].distance, 100.0f, 1e-3f, "Far plane distance == +100");

    bindings::Bounds inside{{0, 0, -10}, {1, 1, 1}};
    bindings::Bounds straddle_near{{0, 0, -0.5f}, {1, 1, 1}};
    bindings::Bounds in_front_of_near{{0, 0, 0}, {0.5f, 0.5f, 0.5f}};
    bindings::Bounds behind_far{{0, 0, -105}, {2, 2, 2}};
    bindings::Bounds outside_left{{-20, 0, -10}, {1, 1, 1}};  // at z=-10, x in [-10, 10]
    bindings::Bounds straddle_right{{10.5f, 0, -10}, {1, 1, 1}};

    expect(test_aabb(planes_arr, &inside), "TestPlanesAABB inside frustum");
    expect(test_aabb(planes_arr, &straddle_near), "TestPlanesAABB straddling near plane");
    expect(!test_aabb(planes_arr, &in_front_of_near), "TestPlanesAABB in front of near plane");
    expect(!test_aabb(planes_arr, &behind_far), "TestPlanesAABB behind far plane");
    expect(!test_aabb(planes_arr, &outside_left), "TestPlanesAABB outside left plane");
    expect(test_aabb(planes_arr, &straddle_right), "TestPlanesAABB straddling right plane");
}

void test_sprite_physics_shape() {
    auto get = test_icall<void (*)(Il2CppObject*, int32_t, Il2CppObject*)>(
        "UnityEngine.Sprite::GetPhysicsShapeImpl(UnityEngine.Sprite,System.Int32,System.Collections.Generic.List_UnityEngine_Vector2)");
    if (!get) return;
    auto* sprite = new Sprite();
    sprite->physics_shapes = {{{1, 2}, {3, 4}, {5, 6}}, {{-2, 3}, {-1, 4}, {0, 3}, {-1, 2}}};
    auto* self = make_wrapper(sprite);
    FakeList list{&g_cls_vec2_list, make_array(&g_cls_vec2, 1), 1, 0};
    auto* output = reinterpret_cast<Il2CppObject*>(&list);
    get(self, 1, output);
    expect(list.size == 4 && il2cpp::il2cpp_array_length(list.items) >= 4 &&
               !std::memcmp(managed::array_data(list.items), sprite->physics_shapes[1].data(), 4 * sizeof(Vector2)),
           "GetPhysicsShape grows the list and copies the selected polygon in order");
    auto* grown = list.items;
    get(self, 0, output);
    expect(list.items == grown && list.size == 3 &&
               !std::memcmp(managed::array_data(list.items), sprite->physics_shapes[0].data(), 3 * sizeof(Vector2)),
           "GetPhysicsShape replaces the previous points in place");
}

void test_no_alloc_resize_list() {
    auto resize = test_icall<void (*)(Il2CppObject*, int32_t)>(
        "UnityEngine.NoAllocHelpers::Internal_ResizeList(System.Object,System.Int32)");

    // Value-type List<int>
    FakeList ilist{};
    ilist.klass = &g_cls_int_list;
    ilist.items = make_array(&g_cls_int32, 4);
    auto* idata = static_cast<int32_t*>(managed::array_data(ilist.items));
    idata[0] = 10;
    idata[1] = 20;
    idata[2] = 30;
    ilist.size = 3;
    ilist.version = 5;

    // Shrink in place: preserves [0..1], clears [2], bumps version
    resize(reinterpret_cast<Il2CppObject*>(&ilist), 2);
    expect_eq(ilist.size, 2, "ResizeList<int> shrink size");
    expect_eq(ilist.version, 6, "ResizeList<int> shrink bumps version");
    expect(idata[0] == 10 && idata[1] == 20 && idata[2] == 0, "ResizeList<int> shrink preserves prefix and zeroes tail");

    // Grow beyond capacity: allocates new array, preserves [0..1], zero-inits [2..5]
    resize(reinterpret_cast<Il2CppObject*>(&ilist), 6);
    expect_eq(ilist.size, 6, "ResizeList<int> grow size");
    expect_eq(ilist.version, 7, "ResizeList<int> grow bumps version");
    expect_eq(il2cpp::il2cpp_array_length(ilist.items), 6u, "ResizeList<int> grow array length");
    auto* grown = static_cast<int32_t*>(managed::array_data(ilist.items));
    expect(grown[0] == 10 && grown[1] == 20 && grown[2] == 0 && grown[5] == 0,
           "ResizeList<int> grow preserves prefix and zeroes new slots");

    // Reference-type List<object>
    FakeList olist{};
    olist.klass = &g_cls_obj_list;
    olist.items = make_array(&g_cls_object, 3);
    auto** odata = static_cast<Il2CppObject**>(managed::array_data(olist.items));
    Il2CppObject* a = make_wrapper(nullptr);
    Il2CppObject* b = make_wrapper(nullptr);
    odata[0] = a;
    odata[1] = b;
    olist.size = 2;
    olist.version = 1;

    resize(reinterpret_cast<Il2CppObject*>(&olist), 1);
    expect_eq(olist.size, 1, "ResizeList<object> shrink size");
    expect_eq(olist.version, 2, "ResizeList<object> shrink bumps version");
    expect(odata[0] == a && odata[1] == nullptr, "ResizeList<object> shrink clears tail ref");

    resize(reinterpret_cast<Il2CppObject*>(&olist), 5);
    expect_eq(olist.size, 5, "ResizeList<object> grow size");
    auto** ogrown = static_cast<Il2CppObject**>(managed::array_data(olist.items));
    expect(ogrown[0] == a && ogrown[1] == nullptr && ogrown[4] == nullptr, "ResizeList<object> grow preserves prefix");
}

void test_unsafe_utility() {
    auto is_blittable = test_icall<bool (*)(Il2CppReflectionType*)>(
        "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::IsBlittable(System.Type)");
    auto size_of = test_icall<int32_t (*)(Il2CppReflectionType*)>(
        "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::SizeOf(System.Type)");
    auto ty = [](FakeClass& c) { return reinterpret_cast<Il2CppReflectionType*>(&c); };

    expect(is_blittable(ty(g_cls_int32)), "UnsafeUtility.IsBlittable(int) == true");
    expect(is_blittable(ty(g_cls_float)), "UnsafeUtility.IsBlittable(float) == true");
    expect(is_blittable(ty(g_cls_enum)), "UnsafeUtility.IsBlittable(enum) == true");
    expect(is_blittable(ty(g_cls_vec3)), "UnsafeUtility.IsBlittable(Vector3) == true");
    expect(is_blittable(ty(g_cls_nested_blittable)), "UnsafeUtility.IsBlittable(NestedBlittable with static ref) == true");
    expect(is_blittable(ty(g_cls_empty_struct)), "UnsafeUtility.IsBlittable(EmptyStruct) == true");
    expect(!is_blittable(ty(g_cls_bool)), "UnsafeUtility.IsBlittable(bool) == false");
    expect(!is_blittable(ty(g_cls_char)), "UnsafeUtility.IsBlittable(char) == false");
    expect(!is_blittable(ty(g_cls_string)), "UnsafeUtility.IsBlittable(string) == false");
    expect(!is_blittable(ty(g_cls_object)), "UnsafeUtility.IsBlittable(object) == false");
    expect(!is_blittable(ty(g_cls_bad_struct)), "UnsafeUtility.IsBlittable(ManagedStruct) == false");
    expect(!is_blittable(ty(g_cls_bool_struct)), "UnsafeUtility.IsBlittable(BoolStruct) == false");
    expect(!is_blittable(nullptr), "UnsafeUtility.IsBlittable(null) == false");

    expect_eq(size_of(ty(g_cls_int32)), 4, "UnsafeUtility.SizeOf(int) == 4");
    expect_eq(size_of(ty(g_cls_vec3)), 12, "UnsafeUtility.SizeOf(Vector3) == 12");
    expect_eq(size_of(ty(g_cls_object)), int32_t(sizeof(void*)), "UnsafeUtility.SizeOf(object) == ptr size");
    expect_eq(size_of(nullptr), 0, "UnsafeUtility.SizeOf(null) == 0");
}

void test_direct_and_system_icalls() {
    // AnimationCurve direct
    auto ac_create = test_icall<intptr_t (*)(Il2CppArray*)>("UnityEngine.AnimationCurve::Internal_Create(UnityEngine.Keyframe[])");
    auto ac_destroy = test_icall<void (*)(intptr_t)>("UnityEngine.AnimationCurve::Internal_Destroy(System.IntPtr)");
    auto ac_len = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.AnimationCurve::get_length()");
    auto ac_add_tv = test_icall<int32_t (*)(Il2CppObject*, float, float)>("UnityEngine.AnimationCurve::AddKey(System.Single,System.Single)");
    auto ac_add_kf = test_icall<int32_t (*)(Il2CppObject*, const NativeKeyframe*)>("UnityEngine.AnimationCurve::AddKey_Internal_Injected(UnityEngine.Keyframe&)");
    auto ac_move = test_icall<int32_t (*)(Il2CppObject*, int32_t, const NativeKeyframe*)>("UnityEngine.AnimationCurve::MoveKey_Injected(System.Int32,UnityEngine.Keyframe&)");
    auto ac_remove = test_icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.AnimationCurve::RemoveKey(System.Int32)");
    auto ac_smooth = test_icall<void (*)(Il2CppObject*, int32_t, float)>("UnityEngine.AnimationCurve::SmoothTangents(System.Int32,System.Single)");

    FakeWrapper curve_w{};
    curve_w.klass = &g_cls_curve;
    curve_w.m_ptr = ac_create(nullptr);
    Il2CppObject* curve_obj = reinterpret_cast<Il2CppObject*>(&curve_w);
    expect_eq(ac_add_tv(curve_obj, 0.0f, 1.0f), 0, "AnimationCurve.AddKey(t,v)");
    NativeKeyframe kf{};
    kf.time = 1.0f;
    kf.value = 5.0f;
    expect_eq(ac_add_kf(curve_obj, &kf), 1, "AnimationCurve.AddKey(Keyframe)");
    expect_eq(ac_len(curve_obj), 2, "AnimationCurve length == 2");
    kf.time = 2.0f;
    expect_eq(ac_move(curve_obj, 1, &kf), 1, "AnimationCurve.MoveKey");
    ac_smooth(curve_obj, 0, 0.5f);
    ac_remove(curve_obj, 0);
    expect_eq(ac_len(curve_obj), 1, "AnimationCurve.RemoveKey length == 1");
    ac_destroy(curve_w.m_ptr);

    // PlayableDirector direct
    auto* pd = new PlayableDirector();
    auto* asset = new Object(ClassID::MonoBehaviour);
    auto* track = new Object(ClassID::MonoBehaviour);
    auto* bound = new GameObject();
    pd->set_playable_asset(asset);
    pd->wrap_mode = 1;
    pd->scene_bindings.push_back({track->instance_id, bound->instance_id});
    Il2CppObject* pd_w = make_wrapper(pd);
    Il2CppObject* asset_w = make_wrapper(asset);
    Il2CppObject* track_w = make_wrapper(track);
    Il2CppObject* bound_w = make_wrapper(bound);
    auto pd_asset = test_icall<Il2CppObject* (*)(Il2CppObject*)>(
        "UnityEngine.Playables.PlayableDirector::Internal_GetPlayableAsset()");
    auto pd_wrap = test_icall<int32_t (*)(Il2CppObject*)>(
        "UnityEngine.Playables.PlayableDirector::GetWrapMode()");
    auto pd_bind = test_icall<Il2CppObject* (*)(Il2CppObject*, Il2CppObject*)>(
        "UnityEngine.Playables.PlayableDirector::GetGenericBinding(UnityEngine.Object)");
    expect(pd_asset(pd_w) == asset_w, "PlayableDirector.Internal_GetPlayableAsset()");
    expect_eq(pd_wrap(pd_w), 1, "PlayableDirector.GetWrapMode()");
    expect(pd_bind(pd_w, track_w) == bound_w, "PlayableDirector.GetGenericBinding()");

    // Canvas direct
    auto* canvas = new Canvas();
    Il2CppObject* canvas_w = make_wrapper(canvas);
    auto c_set_mode = test_icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.Canvas::set_renderMode(UnityEngine.RenderMode)");
    auto c_get_mode = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Canvas::get_renderMode()");
    auto c_set_ch = test_icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.Canvas::set_additionalShaderChannels(UnityEngine.AdditionalCanvasShaderChannels)");
    auto c_get_ch = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Canvas::get_additionalShaderChannels()");
    c_set_mode(canvas_w, 2);
    expect_eq(c_get_mode(canvas_w), 2, "Canvas.set_renderMode direct");
    c_set_ch(canvas_w, 25);
    expect_eq(c_get_ch(canvas_w), 25, "Canvas.additionalShaderChannels direct");

    // GameObject.isStaticBatchable & Component.GetComponent(string)
    auto* go = new GameObject();
    Il2CppObject* go_w = make_wrapper(go);
    auto go_batchable = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.GameObject::get_isStaticBatchable()");
    expect(!go_batchable(go_w), "GameObject.isStaticBatchable default false");
    go->is_static = true;
    expect(go_batchable(go_w), "GameObject.isStaticBatchable follows is_static");
    auto comp_get = test_icall<Il2CppObject* (*)(Il2CppObject*, Il2CppString*)>("UnityEngine.Component::GetComponent(System.String)");
    expect(comp_get(go_w, make_str("NoSuchComponent")) == nullptr, "Component.GetComponent(string) missing -> null");

    // Application / QualitySettings / Time / Debug / SystemInfo / Screen / Input / XR / Audio / Profiler
    auto set_bg = test_icall<void (*)(bool)>("UnityEngine.Application::set_runInBackground(System.Boolean)");
    auto get_bg = test_icall<bool (*)()>("UnityEngine.Application::get_runInBackground()");
    set_bg(true);
    expect(get_bg(), "Application.runInBackground true");
    set_bg(false);
    expect(!get_bg(), "Application.runInBackground false");
    expect(test_icall<bool (*)()>("UnityEngine.Application::HasProLicense()")(), "Application.HasProLicense true");

    auto set_sh = test_icall<void (*)(int32_t)>("UnityEngine.QualitySettings::set_shadows(UnityEngine.ShadowQuality)");
    auto get_sh = test_icall<int32_t (*)()>("UnityEngine.QualitySettings::get_shadows()");
    set_sh(0);
    expect_eq(get_sh(), 0, "QualitySettings.shadows Disable");
    set_sh(2);
    expect_eq(get_sh(), 2, "QualitySettings.shadows All");

    player::state.frame_count = 42;
    player::state.fixed_delta_time = 0.02f;
    expect_eq(test_icall<int32_t (*)()>("UnityEngine.Time::get_renderedFrameCount()")(), 42, "Time.renderedFrameCount");
    expect_near(test_icall<float (*)()>("UnityEngine.Time::get_fixedUnscaledDeltaTime()")(), 0.02f, 1e-6f,
                "Time.fixedUnscaledDeltaTime");
    test_icall<void (*)(float)>("UnityEngine.Time::set_captureDeltaTime(System.Single)")(0.016f);

    expect(!test_icall<bool (*)()>("UnityEngine.Debug::get_isDebugBuild()")(), "Debug.isDebugBuild false");
    uint8_t stack_buf[64] = {};
    expect_eq(test_icall<int32_t (*)(uint8_t*, int32_t, Il2CppString*)>(
                  "UnityEngine.Debug::ExtractStackTraceNoAlloc(System.Byte*,System.Int32,System.String)")(
                  stack_buf, 64, nullptr),
              0, "Debug.ExtractStackTraceNoAlloc without stack walker returns 0");

    expect(!read_str(test_icall<Il2CppString* (*)()>("UnityEngine.SystemInfo::GetDeviceModel()")()).empty(),
           "SystemInfo.GetDeviceModel");
    expect(!read_str(test_icall<Il2CppString* (*)()>("UnityEngine.SystemInfo::GetDeviceName()")()).empty(),
           "SystemInfo.GetDeviceName");
    expect(!read_str(test_icall<Il2CppString* (*)()>("UnityEngine.SystemInfo::GetGraphicsDeviceName()")()).empty(),
           "SystemInfo.GetGraphicsDeviceName");
    expect(!read_str(test_icall<Il2CppString* (*)()>("UnityEngine.SystemInfo::GetProcessorType()")()).empty(),
           "SystemInfo.GetProcessorType");
    expect(test_icall<int32_t (*)()>("UnityEngine.SystemInfo::GetProcessorFrequencyMHz()")() > 0,
           "SystemInfo.GetProcessorFrequencyMHz > 0");
    expect(test_icall<bool (*)()>("UnityEngine.SystemInfo::SupportsAudio()")(), "SystemInfo.SupportsAudio true");

    expect(test_icall<float (*)()>("UnityEngine.Screen::get_dpi()")() >= 10.0f, "Screen.dpi >= 10");
    auto req_orient = test_icall<void (*)(int32_t)>("UnityEngine.Screen::RequestOrientation(UnityEngine.ScreenOrientation)");
    auto get_orient = test_icall<int32_t (*)()>("UnityEngine.Screen::GetScreenOrientation()");
    expect_eq(get_orient(), 3, "Screen.orientation default LandscapeLeft");
    req_orient(4);
    expect_eq(get_orient(), 4, "Screen.RequestOrientation updates orientation");

    expect_near(test_icall<float (*)()>("UnityEngine.ScalableBufferManager::get_widthScaleFactor()")(), 1.0f, 1e-6f,
                "ScalableBufferManager.widthScaleFactor == 1");
    expect_near(test_icall<float (*)()>("UnityEngine.ScalableBufferManager::get_heightScaleFactor()")(), 1.0f, 1e-6f,
                "ScalableBufferManager.heightScaleFactor == 1");
    test_icall<void (*)(float, float)>("UnityEngine.ScalableBufferManager::ResizeBuffers(System.Single,System.Single)")(0.5f, 0.5f);

    // Input IME / accel / touchPressure
    auto set_ime = test_icall<void (*)(int32_t)>("UnityEngine.Input::set_imeCompositionMode(UnityEngine.IMECompositionMode)");
    auto get_ime = test_icall<int32_t (*)()>("UnityEngine.Input::get_imeCompositionMode()");
    set_ime(1);
    expect_eq(get_ime(), 1, "Input.imeCompositionMode round-trip");
    auto set_cpos = test_icall<void (*)(const Vector2*)>("UnityEngine.Input::set_compositionCursorPos_Injected(UnityEngine.Vector2&)");
    auto get_cpos = test_icall<void (*)(Vector2*)>("UnityEngine.Input::get_compositionCursorPos_Injected(UnityEngine.Vector2&)");
    Vector2 cp_in{12.5f, 34.0f}, cp_out{};
    set_cpos(&cp_in);
    get_cpos(&cp_out);
    expect_near(cp_out.x, 12.5f, 1e-6f, "Input.compositionCursorPos x");
    expect_near(cp_out.y, 34.0f, 1e-6f, "Input.compositionCursorPos y");
    Vector3 acc{1, 2, 3};
    test_icall<void (*)(Vector3*)>("UnityEngine.Input::get_acceleration_Injected(UnityEngine.Vector3&)")(&acc);
    expect(acc.x == 0 && acc.y == 0 && acc.z == 0, "Input.acceleration zero");
    expect(!test_icall<bool (*)()>("UnityEngine.Input::get_touchPressureSupported()")(), "Input.touchPressureSupported false");

    // XRSettings
    expect(!test_icall<bool (*)()>("UnityEngine.XR.XRSettings::get_enabled()")(), "XRSettings.enabled false");
    expect(!test_icall<bool (*)()>("UnityEngine.XR.XRSettings::get_isDeviceActive()")(), "XRSettings.isDeviceActive false");
    expect_eq(test_icall<int32_t (*)()>("UnityEngine.XR.XRSettings::get_eyeTextureWidth()")(), 0, "XRSettings.eyeTextureWidth 0");
    expect_eq(test_icall<int32_t (*)()>("UnityEngine.XR.XRSettings::get_eyeTextureHeight()")(), 0, "XRSettings.eyeTextureHeight 0");
    expect_near(test_icall<float (*)()>("UnityEngine.XR.XRSettings::get_eyeTextureResolutionScale()")(), 1.0f, 1e-6f, "XRSettings.eyeTextureResolutionScale 1");
    expect_near(test_icall<float (*)()>("UnityEngine.XR.XRSettings::get_renderViewportScaleInternal()")(), 1.0f, 1e-6f, "XRSettings.renderViewportScaleInternal 1");
    expect_eq(test_icall<int32_t (*)()>("UnityEngine.XR.XRSettings::get_stereoRenderingMode()")(), 0, "XRSettings.stereoRenderingMode 0");
    expect_eq(read_str(test_icall<Il2CppString* (*)()>("UnityEngine.XR.XRSettings::get_loadedDeviceName()")()), std::string(""), "XRSettings.loadedDeviceName empty");
    Il2CppArray* devs = test_icall<Il2CppArray* (*)()>("UnityEngine.XR.XRSettings::get_supportedDevices()")();
    expect_eq(il2cpp::il2cpp_array_length(devs), 0u, "XRSettings.supportedDevices empty");
    uint8_t rtdesc[52];
    std::memset(rtdesc, 0xaa, sizeof rtdesc);
    test_icall<void (*)(void*)>("UnityEngine.XR.XRSettings::get_eyeTextureDesc_Injected(UnityEngine.RenderTextureDescriptor&)")(rtdesc);
    bool all_zero = true;
    for (uint8_t byte : rtdesc)
        if (byte != 0) all_zero = false;
    expect(all_zero, "XRSettings.eyeTextureDesc zeroed");

    // AudioSettings + spectrum zeroing
    radical::test::set_env("RADICAL_AUDIO", "null");
    expect(test_icall<int32_t (*)()>("UnityEngine.AudioSettings::GetSampleRate()")() > 0, "AudioSettings.GetSampleRate > 0");
    expect_eq(test_icall<int32_t (*)()>("UnityEngine.AudioSettings::GetSpeakerMode()")(), 2, "AudioSettings.GetSpeakerMode Stereo");
    Il2CppArray* spec = make_array(&g_cls_float, 64);
    auto* sf = static_cast<float*>(managed::array_data(spec));
    sf[0] = 1.0f;
    sf[63] = 2.0f;
    test_icall<void (*)(Il2CppObject*, Il2CppArray*, int32_t, int32_t)>(
        "UnityEngine.AudioSource::GetSpectrumDataHelper(UnityEngine.AudioSource,System.Single[],System.Int32,UnityEngine.FFTWindow)")(
        nullptr, spec, 0, 0);
    expect(sf[0] == 0.0f && sf[63] == 0.0f, "AudioSource.GetSpectrumDataHelper zeroes samples");
    sf[0] = 3.0f;
    test_icall<void (*)(Il2CppArray*, int32_t, int32_t)>(
        "UnityEngine.AudioListener::GetSpectrumDataHelper(System.Single[],System.Int32,UnityEngine.FFTWindow)")(
        spec, 0, 0);
    expect(sf[0] == 0.0f, "AudioListener.GetSpectrumDataHelper zeroes samples");

    // AudioSource.Pause / UnPause registered
    expect(icalls::registered_for_test("UnityEngine.AudioSource::Pause()") != nullptr, "AudioSource.Pause registered");
    expect(icalls::registered_for_test("UnityEngine.AudioSource::UnPause()") != nullptr, "AudioSource.UnPause registered");

    // Honest no-op / profiler / text / log icalls registered & callable
    expect_eq(test_icall<intptr_t (*)(Il2CppString*, uint16_t, int32_t, int32_t)>(
                  "Unity.Profiling.LowLevel.Unsafe.ProfilerUnsafeUtility::CreateMarker(System.String,System.UInt16,Unity.Profiling.LowLevel.MarkerFlags,System.Int32)")(
                  make_str("Test"), 1, 0, 0),
              intptr_t(0), "ProfilerUnsafeUtility.CreateMarker returns 0");
    test_icall<void (*)(intptr_t)>("Unity.Profiling.LowLevel.Unsafe.ProfilerUnsafeUtility::BeginSample(System.IntPtr)")(0);
    test_icall<void (*)(intptr_t)>("Unity.Profiling.LowLevel.Unsafe.ProfilerUnsafeUtility::EndSample(System.IntPtr)")(0);
    test_icall<void (*)(Il2CppString*, Il2CppObject*)>("UnityEngine.UISystemProfilerApi::AddMarker(System.String,UnityEngine.Object)")(make_str("M"), nullptr);
    test_icall<void (*)(int32_t)>("UnityEngine.UISystemProfilerApi::BeginSample(UnityEngine.UISystemProfilerApi/SampleType)")(0);
    test_icall<void (*)(int32_t)>("UnityEngine.UISystemProfilerApi::EndSample(UnityEngine.UISystemProfilerApi/SampleType)")(0);
    test_icall<void (*)(Il2CppObject*, Il2CppString*)>("UnityEngine.TextMesh::set_text(System.String)")(nullptr, make_str("hi"));
    test_icall<void (*)(Il2CppObject*, bool)>("UnityEngine.MonoBehaviour::set_useGUILayout(System.Boolean)")(nullptr, false);
    test_icall<void (*)(Il2CppString*)>("UnityEngine.UnityLogWriter::WriteStringToUnityLogImpl(System.String)")(make_str("log line\n"));
}

}  // namespace

RADICAL_TEST_MAIN() {
    setup_fake_il2cpp();
    test_scene_utility();
    test_color_utility();
    test_math_icalls();
    test_geometry_utility();
    test_no_alloc_resize_list();
    test_sprite_physics_shape();
    test_unsafe_utility();
    test_direct_and_system_icalls();
    audio::shutdown();
    return radical::test::summary("u2020_core_bindings");
}
