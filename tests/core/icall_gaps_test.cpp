// Headless tests for P0/P1/P2 Unity icalls:
// - UnityEngine.JsonUtility::{ToJsonInternal, FromJsonInternal} (_Injected and direct)
// - UnityEngine.Time::get_smoothDeltaTime()
// - UnityEngine.Gradient::{Init, Cleanup, Evaluate, Internal_Equals, colorKeys, alphaKeys, mode, colorSpace, SetKeys}
// - UnityEngine.Object::ForceLoadFromInstanceID_Injected(UnityEngine.EntityId&)
// - UnityEngine.Input::{get_anyKey, get_anyKeyDown}
// - Unity.Collections.LowLevel.Unsafe.UnsafeUtility::{Malloc, MallocTracked, Free, FreeTracked, MemCpy, MemMove, MemSet, MemCmp}
// - UnityEngine.Sprite::{GetPhysicsShapeCount, GetPhysicsShapePointCount}
// - UnityEngine.Tilemaps.Tilemap::Internal_GetUsedTilesNonAlloc
// - UnityEngine.Mesh::{GetLodCount, GetIndicesImpl, GetTrianglesImpl}
// - UnityEngine.GameObject::{get_isStatic, set_isStatic}
// - UnityEngine.RenderTexture::{get_depth, set_depth}
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "assets/assets.h"
#include "assets/managed_fields.h"
#include "bindings/marshal.h"
#include "core/gradient.h"
#include "core/math.h"
#include "core/object.h"
#include "input/input.h"
#include "player/player.h"
#include "player/timing.h"
#include "render/objects.h"
#include "render/sprite.h"
#include "render/tilemap.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"
#include "serialize/bundle.h"
#include "serialize/io.h"
#include "serialize/serialized_file.h"
#include "test_assert.h"
#include "test_runner.h"

namespace {

using namespace radical;
using namespace radical::render;
using managed::BlittableArrayWrapper;
using managed::ManagedSpanWrapper;
using radical::test::expect;
using radical::test::expect_eq;
using radical::test::expect_near;
using radical::test::test_icall;

// --- Minimal Mock IL2CPP Reflection Runtime (for JsonUtility / managed icall tests) -------

struct FakeType;
struct FakeClass;
struct FakeField;

struct FakeObjectHeader {
    FakeClass* klass = nullptr;
    void* monitor = nullptr;
};
static_assert(sizeof(FakeObjectHeader) == 2 * sizeof(void*), "Standard Il2CppObject header");

struct FakeString {
    FakeObjectHeader hdr;
    int32_t length = 0;
    std::vector<uint16_t> chars;  // stored separately; chars_ptr points into chars.data()
};

struct FakeArray {
    FakeObjectHeader hdr;
    uint32_t length = 0;
    std::vector<uint8_t> data;
};

struct FakeType {
    int type_enum = IL2CPP_TYPE_CLASS;
    FakeClass* klass = nullptr;
};

struct FakeField {
    std::string name;
    FakeType type;
    size_t offset = 0;
    int flags = kFieldPublic;
    bool has_serialize_field = false;
};

struct FakeMethod {
    std::string name;
    int argc = 0;
    void (*fn)(Il2CppObject* obj) = nullptr;
};

struct FakeClass {
    std::string ns;
    std::string name;
    FakeClass* parent = nullptr;
    FakeClass* elem_class = nullptr;
    FakeType type;
    FakeType enum_base;
    bool is_valuetype = false;
    bool is_enum = false;
    bool is_abstract = false;
    int flags = kTypeSerializable;
    int32_t value_size = 0;
    int32_t instance_size = int32_t(sizeof(FakeObjectHeader));
    int array_elem_size = int(sizeof(void*));
    std::vector<FakeField> fields;
    std::vector<FakeMethod> methods;
};

struct MockHeap {
    std::vector<std::unique_ptr<uint8_t[]>> objects;
    std::vector<std::unique_ptr<FakeString>> strings;
    std::vector<std::unique_ptr<FakeArray>> arrays;
    FakeClass* serialize_field_attr = nullptr;
    std::unordered_map<std::string, FakeClass*> by_name;
    Il2CppDomain* dummy_domain = reinterpret_cast<Il2CppDomain*>(uintptr_t(0x1000));
    const Il2CppAssembly* dummy_asms[1] = {reinterpret_cast<const Il2CppAssembly*>(uintptr_t(0x2000))};
    const Il2CppImage* dummy_img = reinterpret_cast<const Il2CppImage*>(uintptr_t(0x3000));

    Il2CppObject* alloc_obj(FakeClass* k) {
        size_t sz = k->is_valuetype ? (sizeof(FakeObjectHeader) + size_t(k->value_size)) : size_t(k->instance_size);
        if (sz < sizeof(FakeObjectHeader)) sz = sizeof(FakeObjectHeader);
        auto mem = std::make_unique<uint8_t[]>(sz);
        std::memset(mem.get(), 0, sz);
        reinterpret_cast<FakeObjectHeader*>(mem.get())->klass = k;
        Il2CppObject* p = reinterpret_cast<Il2CppObject*>(mem.get());
        objects.push_back(std::move(mem));
        return p;
    }

    Il2CppString* alloc_str(const char* utf8, uint32_t len) {
        auto s = std::make_unique<FakeString>();
        std::u16string u16 = managed::utf8_to_utf16(std::string_view(utf8, len));
        s->length = int32_t(u16.size());
        s->chars.assign(u16.begin(), u16.end());
        s->chars.push_back(0);
        Il2CppString* p = reinterpret_cast<Il2CppString*>(s.get());
        strings.push_back(std::move(s));
        return p;
    }

    Il2CppArray* alloc_arr(FakeClass* elem, uintptr_t len) {
        auto a = std::make_unique<FakeArray>();
        a->length = uint32_t(len);
        const size_t stride = size_t(elem ? elem->array_elem_size : int(sizeof(void*)));
        a->data.assign(size_t(len) * stride, 0);
        Il2CppArray* p = reinterpret_cast<Il2CppArray*>(a.get());
        arrays.push_back(std::move(a));
        return p;
    }
};

MockHeap* g_mock = nullptr;

void install_mock_il2cpp(MockHeap* m) {
    g_mock = m;
    il2cpp::il2cpp_domain_get = []() -> Il2CppDomain* { return g_mock ? g_mock->dummy_domain : nullptr; };
    il2cpp::il2cpp_domain_get_assemblies = [](const Il2CppDomain*, size_t* n) -> const Il2CppAssembly** {
        if (!g_mock) { *n = 0; return nullptr; }
        *n = 1;
        return g_mock->dummy_asms;
    };
    il2cpp::il2cpp_assembly_get_image = [](const Il2CppAssembly*) -> const Il2CppImage* {
        return g_mock ? g_mock->dummy_img : nullptr;
    };
    il2cpp::il2cpp_image_get_name = [](const Il2CppImage*) -> const char* { return "Assembly-CSharp.dll"; };
    il2cpp::il2cpp_class_from_name = [](const Il2CppImage*, const char* ns, const char* name) -> Il2CppClass* {
        if (!g_mock || !name) return nullptr;
        std::string key = (ns && *ns) ? (std::string(ns) + "." + name) : std::string(name);
        auto it = g_mock->by_name.find(key);
        return it != g_mock->by_name.end() ? reinterpret_cast<Il2CppClass*>(it->second) : nullptr;
    };
    il2cpp::il2cpp_class_get_image = [](Il2CppClass*) -> const Il2CppImage* {
        return g_mock ? g_mock->dummy_img : nullptr;
    };
    il2cpp::il2cpp_class_get_name = [](Il2CppClass* k) -> const char* {
        return k ? reinterpret_cast<FakeClass*>(k)->name.c_str() : "";
    };
    il2cpp::il2cpp_class_get_namespace = [](Il2CppClass* k) -> const char* {
        return k ? reinterpret_cast<FakeClass*>(k)->ns.c_str() : "";
    };
    il2cpp::il2cpp_class_get_parent = [](Il2CppClass* k) -> Il2CppClass* {
        return k ? reinterpret_cast<Il2CppClass*>(reinterpret_cast<FakeClass*>(k)->parent) : nullptr;
    };
    il2cpp::il2cpp_class_get_declaring_type = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_class_get_element_class = [](Il2CppClass* k) -> Il2CppClass* {
        return k ? reinterpret_cast<Il2CppClass*>(reinterpret_cast<FakeClass*>(k)->elem_class) : nullptr;
    };
    il2cpp::il2cpp_class_get_type = [](Il2CppClass* k) -> const Il2CppType* {
        return k ? reinterpret_cast<const Il2CppType*>(&reinterpret_cast<FakeClass*>(k)->type) : nullptr;
    };
    il2cpp::il2cpp_class_from_type = [](const Il2CppType* t) -> Il2CppClass* {
        return t ? reinterpret_cast<Il2CppClass*>(reinterpret_cast<const FakeType*>(t)->klass) : nullptr;
    };
    il2cpp::il2cpp_class_from_system_type = [](Il2CppReflectionType* t) -> Il2CppClass* {
        return reinterpret_cast<Il2CppClass*>(t);
    };
    il2cpp::il2cpp_class_is_valuetype = [](const Il2CppClass* k) -> bool {
        return k && reinterpret_cast<const FakeClass*>(k)->is_valuetype;
    };
    il2cpp::il2cpp_class_is_enum = [](const Il2CppClass* k) -> bool {
        return k && reinterpret_cast<const FakeClass*>(k)->is_enum;
    };
    il2cpp::il2cpp_class_is_abstract = [](const Il2CppClass* k) -> bool {
        return k && reinterpret_cast<const FakeClass*>(k)->is_abstract;
    };
    il2cpp::il2cpp_class_is_subclass_of = [](Il2CppClass* k, Il2CppClass* base, bool) -> bool {
        for (auto* c = reinterpret_cast<FakeClass*>(k); c; c = c->parent)
            if (reinterpret_cast<Il2CppClass*>(c) == base) return true;
        return false;
    };
    il2cpp::il2cpp_class_get_flags = [](const Il2CppClass* k) -> int {
        return k ? reinterpret_cast<const FakeClass*>(k)->flags : 0;
    };
    il2cpp::il2cpp_class_value_size = [](Il2CppClass* k, uint32_t* align) -> int32_t {
        if (align) *align = 4;
        return k ? reinterpret_cast<FakeClass*>(k)->value_size : 0;
    };
    il2cpp::il2cpp_class_instance_size = [](Il2CppClass* k) -> int32_t {
        return k ? reinterpret_cast<FakeClass*>(k)->instance_size : int32_t(sizeof(FakeObjectHeader));
    };
    il2cpp::il2cpp_class_array_element_size = [](const Il2CppClass* k) -> int {
        return k ? reinterpret_cast<const FakeClass*>(k)->array_elem_size : int(sizeof(void*));
    };
    il2cpp::il2cpp_class_enum_basetype = [](Il2CppClass* k) -> const Il2CppType* {
        return k ? reinterpret_cast<const Il2CppType*>(&reinterpret_cast<FakeClass*>(k)->enum_base) : nullptr;
    };
    il2cpp::il2cpp_class_get_fields = [](Il2CppClass* k, void** iter) -> FieldInfo* {
        if (!k || !iter) return nullptr;
        auto* fc = reinterpret_cast<FakeClass*>(k);
        uintptr_t idx = reinterpret_cast<uintptr_t>(*iter);
        if (idx >= fc->fields.size()) return nullptr;
        *iter = reinterpret_cast<void*>(idx + 1);
        return reinterpret_cast<FieldInfo*>(&fc->fields[idx]);
    };
    il2cpp::il2cpp_class_get_field_from_name = [](Il2CppClass* k, const char* name) -> FieldInfo* {
        if (!k || !name) return nullptr;
        auto* fc = reinterpret_cast<FakeClass*>(k);
        for (auto& f : fc->fields)
            if (f.name == name) return reinterpret_cast<FieldInfo*>(&f);
        return nullptr;
    };
    il2cpp::il2cpp_field_get_name = [](FieldInfo* f) -> const char* {
        return f ? reinterpret_cast<FakeField*>(f)->name.c_str() : "";
    };
    il2cpp::il2cpp_field_get_type = [](FieldInfo* f) -> const Il2CppType* {
        return f ? reinterpret_cast<const Il2CppType*>(&reinterpret_cast<FakeField*>(f)->type) : nullptr;
    };
    il2cpp::il2cpp_field_get_offset = [](FieldInfo* f) -> size_t {
        return f ? reinterpret_cast<FakeField*>(f)->offset : 0;
    };
    il2cpp::il2cpp_field_get_flags = [](FieldInfo* f) -> int {
        return f ? reinterpret_cast<FakeField*>(f)->flags : 0;
    };
    il2cpp::il2cpp_field_has_attribute = [](FieldInfo* f, Il2CppClass* attr) -> bool {
        if (!f || !g_mock) return false;
        return reinterpret_cast<FakeClass*>(attr) == g_mock->serialize_field_attr &&
               reinterpret_cast<FakeField*>(f)->has_serialize_field;
    };
    il2cpp::il2cpp_type_get_type = [](const Il2CppType* t) -> int {
        return t ? reinterpret_cast<const FakeType*>(t)->type_enum : IL2CPP_TYPE_VOID;
    };
    il2cpp::il2cpp_object_new = [](const Il2CppClass* k) -> Il2CppObject* {
        return (g_mock && k) ? g_mock->alloc_obj(const_cast<FakeClass*>(reinterpret_cast<const FakeClass*>(k)))
                             : nullptr;
    };
    il2cpp::il2cpp_object_get_class = [](Il2CppObject* o) -> Il2CppClass* {
        return o ? reinterpret_cast<Il2CppClass*>(reinterpret_cast<FakeObjectHeader*>(o)->klass) : nullptr;
    };
    il2cpp::il2cpp_class_get_method_from_name = [](Il2CppClass* k, const char* name, int argc) -> const MethodInfo* {
        if (!k || !name) return nullptr;
        auto* fc = reinterpret_cast<FakeClass*>(k);
        for (const auto& m : fc->methods) {
            if (m.name == name && m.argc == argc) return reinterpret_cast<const MethodInfo*>(&m);
        }
        return nullptr;
    };
    il2cpp::il2cpp_runtime_invoke = [](const MethodInfo* m, void* obj, void**, Il2CppException** exc) -> Il2CppObject* {
        if (exc) *exc = nullptr;
        if (m) {
            const auto* fm = reinterpret_cast<const FakeMethod*>(m);
            if (fm->fn) fm->fn(static_cast<Il2CppObject*>(obj));
        }
        return nullptr;
    };
    il2cpp::il2cpp_string_new_len = [](const char* s, uint32_t len) -> Il2CppString* {
        return g_mock ? g_mock->alloc_str(s ? s : "", len) : nullptr;
    };
    il2cpp::il2cpp_string_new = [](const char* s) -> Il2CppString* {
        return g_mock ? g_mock->alloc_str(s ? s : "", s ? uint32_t(std::strlen(s)) : 0u) : nullptr;
    };
    il2cpp::il2cpp_string_length = [](Il2CppString* s) -> int32_t {
        return s ? reinterpret_cast<FakeString*>(s)->length : 0;
    };
    il2cpp::il2cpp_string_chars = [](Il2CppString* s) -> Il2CppChar* {
        return s ? reinterpret_cast<Il2CppChar*>(reinterpret_cast<FakeString*>(s)->chars.data()) : nullptr;
    };
    il2cpp::il2cpp_array_new = [](Il2CppClass* elem, uintptr_t len) -> Il2CppArray* {
        return g_mock ? g_mock->alloc_arr(reinterpret_cast<FakeClass*>(elem), len) : nullptr;
    };
    il2cpp::il2cpp_array_length = [](Il2CppArray* a) -> uint32_t {
        return a ? reinterpret_cast<FakeArray*>(a)->length : 0u;
    };
    il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* a) -> void* {
        if (!a) return nullptr;
        auto* fa = reinterpret_cast<FakeArray*>(a);
        return fa->data.empty() ? nullptr : fa->data.data();
    };
    il2cpp::il2cpp_gc_wbarrier_set_field = [](Il2CppObject*, void** slot, void* val) { *slot = val; };
    il2cpp::il2cpp_gc_alloc_fixed = [](size_t n) -> void* { return std::calloc(1, n); };
    il2cpp::il2cpp_gchandle_new = [](Il2CppObject* o, bool) -> Il2CppGCHandle { return o; };
    il2cpp::il2cpp_gchandle_get_target = [](Il2CppGCHandle h) -> Il2CppObject* {
        return reinterpret_cast<Il2CppObject*>(h);
    };
    il2cpp::il2cpp_gchandle_free = [](Il2CppGCHandle) {};
}

struct Utf16Span {
    std::u16string buf;
    ManagedSpanWrapper span{};
    explicit Utf16Span(const std::string& utf8) : buf(managed::utf8_to_utf16(utf8)) {
        span.begin = buf.empty() ? reinterpret_cast<void*>(uintptr_t(1)) : static_cast<void*>(buf.data());
        span.length = int32_t(buf.size());
    }
};

std::string consume_out_string(ManagedSpanWrapper& out) {
    std::string s = managed::to_utf8(&out);
    if (out.length > 0 && out.begin) managed::bindings_free(out.begin);
    out.begin = nullptr;
    out.length = 0;
    return s;
}

// --- Test 1: UnityEngine.JsonUtility ------------------------------------------------------

struct GridNodeManaged {
    FakeObjectHeader hdr;
    uint8_t walkable;
    Vector2 worldPosition;
    int32_t gridX;
    int32_t gridY;
    int32_t gCost;
    int32_t hCost;
};

struct InnerStruct {
    int32_t code;
    float weight;
};

struct NestedClassManaged {
    FakeObjectHeader hdr;
    int32_t id;
    Il2CppString* label;
};

struct ListIntManaged {
    FakeObjectHeader hdr;
    Il2CppArray* items;
    int32_t size;
    int32_t version;
};

struct RichManaged {
    FakeObjectHeader hdr;
    uint8_t flag;
    int8_t i8;
    uint8_t u8;
    int16_t i16;
    uint16_t u16;
    int32_t i32;
    uint32_t u32;
    int64_t i64;
    uint64_t u64;
    float f32;
    double f64;
    int32_t mode_enum;
    Il2CppString* text;
    Vector3 pos;
    Color col;
    uint8_t col32[4];
    Rect rect;
    InnerStruct inner;
    Il2CppObject* nested;
    Il2CppArray* scores;
    Il2CppObject* tags_list;
    int32_t private_serialized;
    int32_t skipped_nonserialized;
    int32_t skipped_private;
};

void test_json_utility(MockHeap& heap) {
    auto to_json_inj = test_icall<void (*)(Il2CppObject*, bool, ManagedSpanWrapper*)>(
        "UnityEngine.JsonUtility::ToJsonInternal_Injected(System.Object,System.Boolean,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto from_json_inj = test_icall<Il2CppObject* (*)(ManagedSpanWrapper*, Il2CppObject*, Il2CppReflectionType*)>(
        "UnityEngine.JsonUtility::FromJsonInternal_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Object,System.Type)");
    auto to_json_dir = test_icall<Il2CppString* (*)(Il2CppObject*, bool)>(
        "UnityEngine.JsonUtility::ToJsonInternal(System.Object,System.Boolean)");
    auto from_json_dir = test_icall<Il2CppObject* (*)(Il2CppString*, Il2CppObject*, Il2CppReflectionType*)>(
        "UnityEngine.JsonUtility::FromJsonInternal(System.String,System.Object,System.Type)");
    if (!to_json_inj || !from_json_inj || !to_json_dir || !from_json_dir) return;

    auto mk = [&](const char* ns, const char* name, int type_enum, bool vt, int32_t vsz, int32_t isz, int esz) {
        auto c = std::make_unique<FakeClass>();
        c->ns = ns;
        c->name = name;
        c->is_valuetype = vt;
        c->value_size = vsz;
        c->instance_size = isz;
        c->array_elem_size = esz;
        c->type = {type_enum, c.get()};
        return c;
    };

    auto cls_obj = mk("System", "Object", IL2CPP_TYPE_OBJECT, false, 0, int32_t(sizeof(FakeObjectHeader)), int(sizeof(void*)));
    auto cls_sf = mk("UnityEngine", "SerializeField", IL2CPP_TYPE_CLASS, false, 0, int32_t(sizeof(FakeObjectHeader)), int(sizeof(void*)));
    auto cls_cb = mk("UnityEngine", "ISerializationCallbackReceiver", IL2CPP_TYPE_CLASS, false, 0, int32_t(sizeof(FakeObjectHeader)), int(sizeof(void*)));
    auto cls_str = mk("System", "String", IL2CPP_TYPE_STRING, false, 0, int32_t(sizeof(FakeObjectHeader)), int(sizeof(void*)));
    auto cls_i32 = mk("System", "Int32", IL2CPP_TYPE_I4, true, 4, int32_t(sizeof(FakeObjectHeader)) + 4, 4);
    auto cls_enum = mk("Test", "Mode", IL2CPP_TYPE_VALUETYPE, true, 4, int32_t(sizeof(FakeObjectHeader)) + 4, 4);
    cls_enum->is_enum = true;
    cls_enum->enum_base = {IL2CPP_TYPE_I4, cls_i32.get()};

    auto cls_vec2 = mk("UnityEngine", "Vector2", IL2CPP_TYPE_VALUETYPE, true, 8, int32_t(sizeof(FakeObjectHeader)) + 8, 8);
    auto cls_vec3 = mk("UnityEngine", "Vector3", IL2CPP_TYPE_VALUETYPE, true, 12, int32_t(sizeof(FakeObjectHeader)) + 12, 12);
    auto cls_color = mk("UnityEngine", "Color", IL2CPP_TYPE_VALUETYPE, true, 16, int32_t(sizeof(FakeObjectHeader)) + 16, 16);
    auto cls_color32 = mk("UnityEngine", "Color32", IL2CPP_TYPE_VALUETYPE, true, 4, int32_t(sizeof(FakeObjectHeader)) + 4, 4);
    auto cls_rect = mk("UnityEngine", "Rect", IL2CPP_TYPE_VALUETYPE, true, 16, int32_t(sizeof(FakeObjectHeader)) + 16, 16);

    heap.serialize_field_attr = cls_sf.get();
    heap.by_name["System.Object"] = cls_obj.get();
    heap.by_name["UnityEngine.SerializeField"] = cls_sf.get();
    heap.by_name["UnityEngine.ISerializationCallbackReceiver"] = cls_cb.get();

    // GridNode class matching Unity's standard pathfinding node serialization format.
    auto cls_node = mk("Test", "GridNode", IL2CPP_TYPE_CLASS, false, 0, int32_t(sizeof(GridNodeManaged)), int(sizeof(void*)));
    cls_node->fields = {
        {"walkable", {IL2CPP_TYPE_BOOLEAN, nullptr}, offsetof(GridNodeManaged, walkable), kFieldPublic, false},
        {"worldPosition", {IL2CPP_TYPE_VALUETYPE, cls_vec2.get()}, offsetof(GridNodeManaged, worldPosition), kFieldPublic, false},
        {"gridX", {IL2CPP_TYPE_I4, nullptr}, offsetof(GridNodeManaged, gridX), kFieldPublic, false},
        {"gridY", {IL2CPP_TYPE_I4, nullptr}, offsetof(GridNodeManaged, gridY), kFieldPublic, false},
        {"gCost", {IL2CPP_TYPE_I4, nullptr}, offsetof(GridNodeManaged, gCost), kFieldPublic, false},
        {"hCost", {IL2CPP_TYPE_I4, nullptr}, offsetof(GridNodeManaged, hCost), kFieldPublic, false},
    };

    {
        const std::string sample =
            R"({"walkable":false,"worldPosition":{"x":-13.914999961853028,"y":-7.090000152587891},"gridX":3,"gridY":7,"gCost":12,"hCost":45})";
        Utf16Span sp(sample);
        Il2CppObject* out = from_json_inj(&sp.span, nullptr, reinterpret_cast<Il2CppReflectionType*>(cls_node.get()));
        expect(out != nullptr, "JsonUtility.FromJson(GridNode) returns non-null");
        if (out) {
            auto* n = reinterpret_cast<GridNodeManaged*>(out);
            expect(!n->walkable, "GridNode.walkable == false");
            expect_near(n->worldPosition.x, -13.915f, 1e-4f, "GridNode.worldPosition.x");
            expect_near(n->worldPosition.y, -7.09f, 1e-4f, "GridNode.worldPosition.y");
            expect_eq(n->gridX, 3, "GridNode.gridX");
            expect_eq(n->gridY, 7, "GridNode.gridY");
            expect_eq(n->gCost, 12, "GridNode.gCost");
            expect_eq(n->hCost, 45, "GridNode.hCost");

            // Round-trip back through ToJsonInternal_Injected & FromJsonInternal (direct)
            ManagedSpanWrapper ret{};
            to_json_inj(out, false, &ret);
            std::string back = consume_out_string(ret);
            expect(back.find("\"gridX\":3") != std::string::npos && back.find("\"walkable\":false") != std::string::npos,
                   "JsonUtility.ToJson(GridNode) emits expected keys");
            Il2CppString* jstr = il2cpp::il2cpp_string_new(back.c_str());
            Il2CppObject* out2 = from_json_dir(jstr, nullptr, reinterpret_cast<Il2CppReflectionType*>(cls_node.get()));
            expect(out2 != nullptr, "Unity 2020 direct FromJsonInternal round-trip returns object");
            if (out2) {
                auto* n2 = reinterpret_cast<GridNodeManaged*>(out2);
                expect_near(n2->worldPosition.x, n->worldPosition.x, 1e-5f, "round-trip worldPosition.x");
                expect_eq(n2->hCost, 45, "round-trip hCost");
            }
        }
    }

    // Rich object with primitives, 64-bit ints, enum, escaped strings, Unity structs, nested struct/class, T[], List<T>.
    auto cls_inner = mk("Test", "InnerStruct", IL2CPP_TYPE_VALUETYPE, true, int32_t(sizeof(InnerStruct)),
                        int32_t(sizeof(FakeObjectHeader) + sizeof(InnerStruct)), int(sizeof(InnerStruct)));
    cls_inner->fields = {
        {"code", {IL2CPP_TYPE_I4, nullptr}, sizeof(FakeObjectHeader) + offsetof(InnerStruct, code), kFieldPublic, false},
        {"weight", {IL2CPP_TYPE_R4, nullptr}, sizeof(FakeObjectHeader) + offsetof(InnerStruct, weight), kFieldPublic, false},
    };

    auto cls_nested = mk("Test", "Nested", IL2CPP_TYPE_CLASS, false, 0, int32_t(sizeof(NestedClassManaged)), int(sizeof(void*)));
    cls_nested->fields = {
        {"id", {IL2CPP_TYPE_I4, nullptr}, offsetof(NestedClassManaged, id), kFieldPublic, false},
        {"label", {IL2CPP_TYPE_STRING, cls_str.get()}, offsetof(NestedClassManaged, label), kFieldPublic, false},
    };

    auto cls_i32_arr = mk("System", "Int32[]", IL2CPP_TYPE_SZARRAY, false, 0, int32_t(sizeof(FakeObjectHeader)), int(sizeof(void*)));
    cls_i32_arr->elem_class = cls_i32.get();

    auto cls_str_arr = mk("System", "String[]", IL2CPP_TYPE_SZARRAY, false, 0, int32_t(sizeof(FakeObjectHeader)), int(sizeof(void*)));
    cls_str_arr->elem_class = cls_str.get();

    auto cls_list_str = mk("System.Collections.Generic", "List`1", IL2CPP_TYPE_GENERICINST, false, 0,
                           int32_t(sizeof(ListIntManaged)), int(sizeof(void*)));
    cls_list_str->fields = {
        {"_items", {IL2CPP_TYPE_SZARRAY, cls_str_arr.get()}, offsetof(ListIntManaged, items), 0, false},
        {"_size", {IL2CPP_TYPE_I4, nullptr}, offsetof(ListIntManaged, size), 0, false},
        {"_version", {IL2CPP_TYPE_I4, nullptr}, offsetof(ListIntManaged, version), 0, false},
    };

    auto cls_rich = mk("Test", "Rich", IL2CPP_TYPE_CLASS, false, 0, int32_t(sizeof(RichManaged)), int(sizeof(void*)));
    cls_rich->fields = {
        {"flag", {IL2CPP_TYPE_BOOLEAN, nullptr}, offsetof(RichManaged, flag), kFieldPublic, false},
        {"i8", {IL2CPP_TYPE_I1, nullptr}, offsetof(RichManaged, i8), kFieldPublic, false},
        {"u8", {IL2CPP_TYPE_U1, nullptr}, offsetof(RichManaged, u8), kFieldPublic, false},
        {"i16", {IL2CPP_TYPE_I2, nullptr}, offsetof(RichManaged, i16), kFieldPublic, false},
        {"u16", {IL2CPP_TYPE_U2, nullptr}, offsetof(RichManaged, u16), kFieldPublic, false},
        {"i32", {IL2CPP_TYPE_I4, nullptr}, offsetof(RichManaged, i32), kFieldPublic, false},
        {"u32", {IL2CPP_TYPE_U4, nullptr}, offsetof(RichManaged, u32), kFieldPublic, false},
        {"i64", {IL2CPP_TYPE_I8, nullptr}, offsetof(RichManaged, i64), kFieldPublic, false},
        {"u64", {IL2CPP_TYPE_U8, nullptr}, offsetof(RichManaged, u64), kFieldPublic, false},
        {"f32", {IL2CPP_TYPE_R4, nullptr}, offsetof(RichManaged, f32), kFieldPublic, false},
        {"f64", {IL2CPP_TYPE_R8, nullptr}, offsetof(RichManaged, f64), kFieldPublic, false},
        {"mode_enum", {IL2CPP_TYPE_VALUETYPE, cls_enum.get()}, offsetof(RichManaged, mode_enum), kFieldPublic, false},
        {"text", {IL2CPP_TYPE_STRING, cls_str.get()}, offsetof(RichManaged, text), kFieldPublic, false},
        {"pos", {IL2CPP_TYPE_VALUETYPE, cls_vec3.get()}, offsetof(RichManaged, pos), kFieldPublic, false},
        {"col", {IL2CPP_TYPE_VALUETYPE, cls_color.get()}, offsetof(RichManaged, col), kFieldPublic, false},
        {"col32", {IL2CPP_TYPE_VALUETYPE, cls_color32.get()}, offsetof(RichManaged, col32), kFieldPublic, false},
        {"rect", {IL2CPP_TYPE_VALUETYPE, cls_rect.get()}, offsetof(RichManaged, rect), kFieldPublic, false},
        {"inner", {IL2CPP_TYPE_VALUETYPE, cls_inner.get()}, offsetof(RichManaged, inner), kFieldPublic, false},
        {"nested", {IL2CPP_TYPE_CLASS, cls_nested.get()}, offsetof(RichManaged, nested), kFieldPublic, false},
        {"scores", {IL2CPP_TYPE_SZARRAY, cls_i32_arr.get()}, offsetof(RichManaged, scores), kFieldPublic, false},
        {"tags_list", {IL2CPP_TYPE_GENERICINST, cls_list_str.get()}, offsetof(RichManaged, tags_list), kFieldPublic, false},
        {"private_serialized", {IL2CPP_TYPE_I4, nullptr}, offsetof(RichManaged, private_serialized), 0, true},
        {"skipped_nonserialized", {IL2CPP_TYPE_I4, nullptr}, offsetof(RichManaged, skipped_nonserialized), kFieldPublic | kFieldNotSerialized, false},
        {"skipped_private", {IL2CPP_TYPE_I4, nullptr}, offsetof(RichManaged, skipped_private), 0, false},
    };

    Il2CppObject* src_obj = heap.alloc_obj(cls_rich.get());
    auto* src = reinterpret_cast<RichManaged*>(src_obj);
    src->flag = 1;
    src->i8 = -42;
    src->u8 = 250;
    src->i16 = -12345;
    src->u16 = 60000;
    src->i32 = -987654321;
    src->u32 = 3000000000u;
    src->i64 = -9007199254740993LL;        // beyond 2^53 double precision
    src->u64 = 18014398509481985ULL;
    src->f32 = 3.25f;
    src->f64 = 2.718281828459045;
    src->mode_enum = 2;
    src->text = il2cpp::il2cpp_string_new("line1\n\"quoted\"\\tab\t\x01\xE3\x81\x82\xF0\x9F\x98\x80");
    src->pos = {1.0f, -2.5f, 3.75f};
    src->col = {0.25f, 0.5f, 0.75f, 1.0f};
    src->col32[0] = 10; src->col32[1] = 20; src->col32[2] = 30; src->col32[3] = 255;
    src->rect = {10.0f, 20.0f, 100.0f, 200.0f};
    src->inner = {77, 1.5f};
    Il2CppObject* n_obj = heap.alloc_obj(cls_nested.get());
    reinterpret_cast<NestedClassManaged*>(n_obj)->id = 99;
    reinterpret_cast<NestedClassManaged*>(n_obj)->label = il2cpp::il2cpp_string_new("nested-ok");
    src->nested = n_obj;
    Il2CppArray* scores_arr = il2cpp::il2cpp_array_new(reinterpret_cast<Il2CppClass*>(cls_i32.get()), 3);
    int32_t sv[3] = {10, -20, 30};
    std::memcpy(managed::array_data(scores_arr), sv, sizeof sv);
    src->scores = scores_arr;
    Il2CppObject* list_obj = heap.alloc_obj(cls_list_str.get());
    auto* lm = reinterpret_cast<ListIntManaged*>(list_obj);
    lm->items = il2cpp::il2cpp_array_new(reinterpret_cast<Il2CppClass*>(cls_str.get()), 4);
    auto** ls = static_cast<Il2CppObject**>(managed::array_data(lm->items));
    ls[0] = reinterpret_cast<Il2CppObject*>(il2cpp::il2cpp_string_new("alpha"));
    ls[1] = reinterpret_cast<Il2CppObject*>(il2cpp::il2cpp_string_new("beta"));
    lm->size = 2;
    src->tags_list = list_obj;
    src->private_serialized = 555;
    src->skipped_nonserialized = 888;
    src->skipped_private = 999;

    // Pretty print ToJson -> verify indentation & excluded fields absent -> FromJson round-trip.
    Il2CppString* pretty_str = to_json_dir(src_obj, true);
    const std::string pretty_json = managed::to_utf8(pretty_str);
    expect(pretty_json.find("\n    \"flag\": true") != std::string::npos, "ToJson(prettyPrint=true) indents fields");
    expect(pretty_json.find("skipped_nonserialized") == std::string::npos, "[NonSerialized] field excluded");
    expect(pretty_json.find("skipped_private") == std::string::npos, "private field without [SerializeField] excluded");
    expect(pretty_json.find("\"private_serialized\": 555") != std::string::npos, "[SerializeField] private field included");

    Utf16Span rich_span(pretty_json);
    Il2CppObject* dst_obj = from_json_inj(&rich_span.span, nullptr, reinterpret_cast<Il2CppReflectionType*>(cls_rich.get()));
    expect(dst_obj != nullptr, "FromJson(Rich) succeeds");
    if (dst_obj) {
        auto* d = reinterpret_cast<RichManaged*>(dst_obj);
        expect_eq(int(d->flag), 1, "Rich.flag");
        expect_eq(int(d->i8), -42, "Rich.i8");
        expect_eq(int(d->u8), 250, "Rich.u8");
        expect_eq(int(d->i16), -12345, "Rich.i16");
        expect_eq(int(d->u16), 60000, "Rich.u16");
        expect_eq(d->i32, -987654321, "Rich.i32");
        expect(d->u32 == 3000000000u, "Rich.u32");
        expect(d->i64 == -9007199254740993LL, "Rich.i64 preserves >53-bit precision");
        expect(d->u64 == 18014398509481985ULL, "Rich.u64 preserves >53-bit precision");
        expect_near(d->f32, 3.25f, 1e-6f, "Rich.f32");
        expect(std::fabs(d->f64 - 2.718281828459045) < 1e-12, "Rich.f64");
        expect_eq(d->mode_enum, 2, "Rich.mode_enum");
        expect_eq(managed::to_utf8(d->text), std::string("line1\n\"quoted\"\\tab\t\x01\xE3\x81\x82\xF0\x9F\x98\x80"),
                  "Rich.text round-trips escapes, control chars, UTF-8 & emoji");
        expect_near(d->pos.z, 3.75f, 1e-6f, "Rich.pos.z");
        expect_near(d->col.b, 0.75f, 1e-6f, "Rich.col.b");
        expect(d->col32[0] == 10 && d->col32[1] == 20 && d->col32[2] == 30 && d->col32[3] == 255, "Rich.col32");
        expect_near(d->rect.width, 100.0f, 1e-6f, "Rich.rect.width");
        expect_eq(d->inner.code, 77, "Rich.inner.code");
        expect_near(d->inner.weight, 1.5f, 1e-6f, "Rich.inner.weight");
        expect(d->nested != nullptr, "Rich.nested created");
        if (d->nested) {
            auto* dn = reinterpret_cast<NestedClassManaged*>(d->nested);
            expect_eq(dn->id, 99, "Rich.nested.id");
            expect_eq(managed::to_utf8(dn->label), std::string("nested-ok"), "Rich.nested.label");
        }
        expect(d->scores != nullptr && il2cpp::il2cpp_array_length(d->scores) == 3, "Rich.scores length == 3");
        if (d->scores) {
            int32_t out_sv[3]{};
            std::memcpy(out_sv, managed::array_data(d->scores), sizeof out_sv);
            expect(out_sv[0] == 10 && out_sv[1] == -20 && out_sv[2] == 30, "Rich.scores elements");
        }
        expect(d->tags_list != nullptr, "Rich.tags_list deserialized");
        if (d->tags_list) {
            auto* dlm = reinterpret_cast<ListIntManaged*>(d->tags_list);
            expect_eq(dlm->size, 2, "Rich.tags_list._size == 2");
            expect(dlm->version >= 1, "Rich.tags_list._version incremented");
            auto** dls = static_cast<Il2CppObject**>(managed::array_data(dlm->items));
            expect_eq(managed::to_utf8(reinterpret_cast<Il2CppString*>(dls[0])), std::string("alpha"), "List[0]");
            expect_eq(managed::to_utf8(reinterpret_cast<Il2CppString*>(dls[1])), std::string("beta"), "List[1]");
        }
        expect_eq(d->private_serialized, 555, "Rich.private_serialized");
        expect_eq(d->skipped_nonserialized, 0, "skipped fields remain default");

        // Surrogate pair decoding (\uD83D\uDE00 -> UTF-8 U+1F600) & FromJsonOverwrite in-place!
        Il2CppObject* prev_nested_ptr = d->nested;
        Utf16Span ow(R"({"i32":42,"text":"\uD83D\uDE00\u0041","unknown_extra":[1,{"k":true}],"nested":{"id":123}})");
        Il2CppObject* ow_ret = from_json_inj(&ow.span, dst_obj, reinterpret_cast<Il2CppReflectionType*>(cls_rich.get()));
        expect(ow_ret == dst_obj, "FromJsonOverwrite returns same target object");
        expect_eq(d->i32, 42, "FromJsonOverwrite updated i32");
        expect_eq(d->private_serialized, 555, "FromJsonOverwrite preserved absent field");
        expect_eq(managed::to_utf8(d->text), std::string("\xF0\x9F\x98\x80" "A"), "surrogate pair \\uD83D\\uDE00 decoded");
        expect(d->nested == prev_nested_ptr, "FromJsonOverwrite mutates existing nested object in-place");
        if (d->nested) {
            auto* dn = reinterpret_cast<NestedClassManaged*>(d->nested);
            expect_eq(dn->id, 123, "FromJsonOverwrite updated nested.id");
            expect_eq(managed::to_utf8(dn->label), std::string("nested-ok"), "FromJsonOverwrite preserved nested.label");
        }

        // Malformed JSON inputs must return nullptr and NEVER mutate objectToOverwrite!
        const char* bad_inputs[] = {
            "{",
            "{\"i32\": 999,}",
            "{\"i32\": 999} trailing",
            "{i32: 999}",
            "{\"text\": \"\\q\"}",
            "{\"text\": \"\\uD800\"}",
            "{\"text\": \"raw\nnewline\"}",
            "[1, 2, 3]",
            "123",
            "\"just a string\"",
        };
        for (const char* bad : bad_inputs) {
            Utf16Span bs(bad);
            Il2CppObject* r = from_json_inj(&bs.span, dst_obj, reinterpret_cast<Il2CppReflectionType*>(cls_rich.get()));
            expect(r == nullptr, std::string("malformed JSON rejected: ") + bad);
            expect_eq(d->i32, 42, "malformed JSON left objectToOverwrite untouched");
        }
        // Excessive nesting depth (> 64) rejected cleanly without stack overflow.
        std::string deep(100, '[');
        deep.append(100, ']');
        Utf16Span ds(std::string("{\"x\":") + deep + "}");
        expect(from_json_inj(&ds.span, dst_obj, reinterpret_cast<Il2CppReflectionType*>(cls_rich.get())) == nullptr,
               "excessive JSON nesting depth rejected cleanly");

        // Empty JSON: no-op on overwrite, null on new object. Whitespace-only JSON is rejected (Unity throws ArgumentException).
        Utf16Span empty_sp("");
        expect(from_json_inj(&empty_sp.span, dst_obj, reinterpret_cast<Il2CppReflectionType*>(cls_rich.get())) == dst_obj,
               "empty JSON is a no-op for FromJsonOverwrite");
        expect(from_json_inj(&empty_sp.span, nullptr, reinterpret_cast<Il2CppReflectionType*>(cls_rich.get())) == nullptr,
               "empty JSON returns null for FromJson");
        Utf16Span ws("   \t\n ");
        expect(from_json_inj(&ws.span, dst_obj, reinterpret_cast<Il2CppReflectionType*>(cls_rich.get())) == nullptr,
               "whitespace-only JSON rejected for FromJsonOverwrite");
        expect(from_json_inj(&ws.span, nullptr, reinterpret_cast<Il2CppReflectionType*>(cls_rich.get())) == nullptr,
               "whitespace-only JSON rejected for FromJson");
        expect_eq(d->i32, 42, "whitespace-only JSON left objectToOverwrite untouched");

        // Double parse overflow (1e400) is rejected before mutating objectToOverwrite (Unity throws ArgumentException).
        d->f64 = 2.5;
        Utf16Span d_ovf(R"({"i32":999,"f64":1e400})");
        expect(from_json_inj(&d_ovf.span, dst_obj, reinterpret_cast<Il2CppReflectionType*>(cls_rich.get())) == nullptr,
               "double overflow (1e400) rejected cleanly");
        expect_eq(d->i32, 42, "double overflow left objectToOverwrite untouched");
        expect(std::fabs(d->f64 - 2.5) < 1e-12, "double overflow left f64 untouched");

        // Numeric overflow / out-of-range / underflow boundary cases (zero UB, matching Unity 6000.3 JSONRead).
        d->i8 = 7;
        d->u8 = 8;
        d->i32 = 42;
        d->u32 = 43;
        d->i64 = 44;
        d->u64 = 45;
        d->f32 = 1.5f;
        d->f64 = 2.5;
        Utf16Span oob(
            R"({"i8":999,"u8":-5,"i32":1e100,"u32":-1,"i64":99999999999999999999999999,"u64":1e100,"f32":1e100})");
        expect(from_json_inj(&oob.span, dst_obj, reinterpret_cast<Il2CppReflectionType*>(cls_rich.get())) == dst_obj,
               "numeric overflow JSON succeeds cleanly without UB");
        expect_eq(int(d->i8), int(int8_t(999)), "i8 (999) narrows via 32-bit cast matching Unity");
        expect_eq(int(d->u8), 251, "negative u8 (-5) wraps to 251 matching Unity");
        expect_eq(d->i32, 0, "out-of-range i32 (1e100) resets to 0 matching Unity");
        expect(d->u32 == 0xFFFFFFFFu, "negative u32 (-1) casts to 0xFFFFFFFF");
        expect(d->i64 == 0, "ERANGE i64 resets to 0 matching Unity");
        expect(d->u64 == 0u, "out-of-range u64 (1e100) resets to 0 matching Unity");
        expect(std::isinf(d->f32) && d->f32 > 0.0f, "float overflow (1e100) becomes +Infinity matching Unity");

        // Exact 64-bit integer limits and double underflow -> 0.0.
        Utf16Span limits_json(
            R"({"i64":-9223372036854775808,"u64":18446744073709551615,"f64":1e-400})");
        expect(from_json_inj(&limits_json.span, dst_obj, reinterpret_cast<Il2CppReflectionType*>(cls_rich.get())) ==
                   dst_obj,
               "exact 64-bit bounds and underflow parse cleanly");
        expect(d->i64 == std::numeric_limits<int64_t>::min(), "exact INT64_MIN parsed");
        expect(d->u64 == std::numeric_limits<uint64_t>::max(), "exact UINT64_MAX parsed");
        expect(d->f64 == 0.0, "1e-400 underflows cleanly to 0.0");

        // +/-FLT_MAX ToJson -> FromJson round-trip must succeed losslessly while 1e39 becomes +Infinity.
        const float fmax = std::numeric_limits<float>::max();
        for (float extreme : {fmax, -fmax}) {
            src->f32 = extreme;
            ManagedSpanWrapper f_out{};
            to_json_inj(src_obj, false, &f_out);
            const std::string f_json = consume_out_string(f_out);
            Utf16Span f_sp(f_json);
            d->f32 = 0.0f;
            expect(from_json_inj(&f_sp.span, dst_obj, reinterpret_cast<Il2CppReflectionType*>(cls_rich.get())) ==
                       dst_obj,
                   "ToJson -> FromJson round-trip of +/-FLT_MAX succeeds");
            expect(d->f32 == extreme, "+/-FLT_MAX round-trips bit-exact through JsonUtility");
        }
        Utf16Span f39(R"({"f32":1e39})");
        d->f32 = 1.25f;
        expect(from_json_inj(&f39.span, dst_obj, reinterpret_cast<Il2CppReflectionType*>(cls_rich.get())) == dst_obj,
               "1e39 float overflow handled cleanly");
        expect(std::isinf(d->f32) && d->f32 > 0.0f, "1e39 casts to +Infinity matching Unity");

        // NaN / Infinity / -Infinity round-trip & duplicate-key first-wins matching Unity RapidJSON.
        src->f32 = std::numeric_limits<float>::quiet_NaN();
        src->f64 = -std::numeric_limits<double>::infinity();
        {
            ManagedSpanWrapper nf_out{};
            to_json_inj(src_obj, false, &nf_out);
            const std::string nf_json = consume_out_string(nf_out);
            expect(nf_json.find("\"f32\":NaN") != std::string::npos, "ToJson emits NaN for float.NaN");
            expect(nf_json.find("\"f64\":-Infinity") != std::string::npos, "ToJson emits -Infinity for -double.Inf");
            Utf16Span nf_sp(nf_json);
            d->f32 = 0.0f;
            d->f64 = 0.0;
            expect(from_json_inj(&nf_sp.span, dst_obj, reinterpret_cast<Il2CppReflectionType*>(cls_rich.get())) == dst_obj,
                   "FromJson parses NaN and -Infinity");
            expect(std::isnan(d->f32), "float.NaN round-trips");
            expect(std::isinf(d->f64) && d->f64 < 0.0, "-double.Infinity round-trips");
        }
        {
            Utf16Span dup_sp(R"({"i32":10,"i32":20})");
            expect(from_json_inj(&dup_sp.span, dst_obj, reinterpret_cast<Il2CppReflectionType*>(cls_rich.get())) == dst_obj,
                   "duplicate key JSON parses");
            expect_eq(d->i32, 10, "duplicate key first occurrence wins matching Unity");
        }
        // Verify managed::raise("System", "ArgumentException", ...) is called when exception hooks are installed.
        {
            struct MockExc {
                std::string ns;
                std::string name;
                std::string msg;
            };
            static MockExc last_exc;
            auto prev_from = il2cpp::il2cpp_exception_from_name_msg;
            auto prev_raise = il2cpp::il2cpp_raise_exception;
            il2cpp::il2cpp_exception_from_name_msg = [](const Il2CppImage*, const char* ns, const char* name,
                                                        const char* msg) -> Il2CppException* {
                last_exc = {ns ? ns : "", name ? name : "", msg ? msg : ""};
                return reinterpret_cast<Il2CppException*>(&last_exc);
            };
            il2cpp::il2cpp_raise_exception = [](Il2CppException* ex) { throw reinterpret_cast<const MockExc*>(ex); };
            bool caught_parse = false;
            try {
                Utf16Span bad_sp("{bad");
                from_json_inj(&bad_sp.span, dst_obj, reinterpret_cast<Il2CppReflectionType*>(cls_rich.get()));
            } catch (const MockExc*) {
                caught_parse = true;
            }
            expect(caught_parse && last_exc.ns == "System" && last_exc.name == "ArgumentException",
                   "malformed JSON raises System.ArgumentException");
            bool caught_arr = false;
            try {
                Utf16Span obj_sp("{}");
                from_json_inj(&obj_sp.span, nullptr, reinterpret_cast<Il2CppReflectionType*>(cls_i32_arr.get()));
            } catch (const MockExc*) {
                caught_arr = true;
            }
            expect(caught_arr && last_exc.ns == "System" && last_exc.name == "ArgumentException",
                   "FromJson with array target type raises System.ArgumentException");
            il2cpp::il2cpp_exception_from_name_msg = prev_from;
            il2cpp::il2cpp_raise_exception = prev_raise;
        }
    }

    // ISerializationCallbackReceiver callbacks execute on ToJson and FromJson / FromJsonOverwrite.
    struct CallbackObj {
        FakeObjectHeader hdr;
        int32_t value;
        int32_t before_calls;
        int32_t after_calls;
    };
    auto cls_cb_impl = mk("Test", "CallbackTarget", IL2CPP_TYPE_CLASS, false, 0, int32_t(sizeof(CallbackObj)),
                          int(sizeof(void*)));
    cls_cb_impl->parent = cls_cb.get();
    cls_cb_impl->fields = {
        {"value", {IL2CPP_TYPE_I4, nullptr}, offsetof(CallbackObj, value), kFieldPublic, false},
    };
    cls_cb_impl->methods = {
        {"OnBeforeSerialize", 0,
         [](Il2CppObject* o) {
             auto* cb = reinterpret_cast<CallbackObj*>(o);
             cb->before_calls++;
             cb->value += 100;
         }},
        {"OnAfterDeserialize", 0,
         [](Il2CppObject* o) {
             auto* cb = reinterpret_cast<CallbackObj*>(o);
             cb->after_calls++;
             cb->value += 1;
         }},
    };
    Il2CppObject* cb_src = heap.alloc_obj(cls_cb_impl.get());
    auto* cbs = reinterpret_cast<CallbackObj*>(cb_src);
    cbs->value = 7;
    ManagedSpanWrapper cb_out{};
    to_json_inj(cb_src, false, &cb_out);
    const std::string cb_json = consume_out_string(cb_out);
    expect_eq(cbs->before_calls, 1, "OnBeforeSerialize invoked during ToJson");
    expect(cb_json.find("\"value\":107") != std::string::npos, "ToJson observed OnBeforeSerialize mutation");

    Utf16Span cb_sp(cb_json);
    Il2CppObject* cb_dst = from_json_inj(&cb_sp.span, nullptr, reinterpret_cast<Il2CppReflectionType*>(cls_cb_impl.get()));
    expect(cb_dst != nullptr, "FromJson(CallbackTarget) succeeded");
    if (cb_dst) {
        auto* cbd = reinterpret_cast<CallbackObj*>(cb_dst);
        expect_eq(cbd->after_calls, 1, "OnAfterDeserialize invoked during FromJson");
        expect_eq(cbd->value, 108, "OnAfterDeserialize observed deserialized value");
    }
}

// --- Test 2: Time.smoothDeltaTime ---------------------------------------------------------

void test_smooth_delta_time() {
    auto get_smooth = test_icall<float (*)()>("UnityEngine.Time::get_smoothDeltaTime()");
    auto get_dt = test_icall<float (*)()>("UnityEngine.Time::get_deltaTime()");
    if (!get_smooth || !get_dt) return;

    player::state.time_scale = 1.0f;
    player::state.maximum_delta_time = 1.0f / 3.0f;
    player::state.in_fixed_update = false;

    const float step = 1.0f / 60.0f;
    player::timing::advance_frame_time(0, step);
    const float f0 = get_smooth();
    expect(f0 > 0.0f, "smoothDeltaTime > 0 on frame 0");
    expect_near(f0, get_dt(), 1e-6f, "smoothDeltaTime initialized to frame 0 deltaTime");

    // Constant frame times stay constant.
    for (int f = 1; f <= 5; f++) {
        player::timing::advance_frame_time(f, step);
        expect_near(get_smooth(), get_dt(), 1e-5f, "smoothDeltaTime matches constant deltaTime");
    }

    // A frame spike is smoothed rather than jumping straight to the spike.
    const float prev = get_smooth();
    player::timing::advance_frame_time(6, 0.1f);
    const float after_spike = get_smooth();
    expect(after_spike > prev && after_spike < 0.05f, "smoothDeltaTime damps a 100ms spike");
    expect_near(after_spike, prev + (get_dt() - prev) * 0.2f, 1e-5f, "EMA weight 0.2 matches formula");

    // timeScale == 0 decays cleanly without NaN or negative values, then recovers when unpaused.
    player::state.time_scale = 0.0f;
    player::timing::advance_frame_time(7, step);
    const float paused = get_smooth();
    expect(std::isfinite(paused) && paused >= 0.0f && paused < after_spike, "timeScale=0 decays smoothDeltaTime");
    player::state.time_scale = 1.0f;
    player::timing::advance_frame_time(8, step);
    expect(get_smooth() > 0.0f, "smoothDeltaTime positive after unpause");
}

// --- Test 3: UnityEngine.Gradient ---------------------------------------------------------

void test_gradient(MockHeap& heap) {
    auto init = test_icall<intptr_t (*)()>("UnityEngine.Gradient::Init()");
    auto cleanup = test_icall<void (*)(intptr_t)>("UnityEngine.Gradient::Cleanup_Injected(System.IntPtr)");
    auto eval = test_icall<void (*)(intptr_t, float, Color*)>(
        "UnityEngine.Gradient::Evaluate_Injected(System.IntPtr,System.Single,UnityEngine.Color&)");
    auto equals = test_icall<bool (*)(intptr_t, intptr_t)>(
        "UnityEngine.Gradient::Internal_Equals_Injected(System.IntPtr,System.IntPtr)");
    auto get_ck = test_icall<void (*)(intptr_t, BlittableArrayWrapper*)>(
        "UnityEngine.Gradient::get_colorKeys_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)");
    auto set_ck = test_icall<void (*)(intptr_t, ManagedSpanWrapper*)>(
        "UnityEngine.Gradient::set_colorKeys_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto get_ak = test_icall<void (*)(intptr_t, BlittableArrayWrapper*)>(
        "UnityEngine.Gradient::get_alphaKeys_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)");
    auto set_ak = test_icall<void (*)(intptr_t, ManagedSpanWrapper*)>(
        "UnityEngine.Gradient::set_alphaKeys_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto get_mode = test_icall<int32_t (*)(intptr_t)>("UnityEngine.Gradient::get_mode_Injected(System.IntPtr)");
    auto set_mode = test_icall<void (*)(intptr_t, int32_t)>(
        "UnityEngine.Gradient::set_mode_Injected(System.IntPtr,UnityEngine.GradientMode)");
    auto get_cs = test_icall<int32_t (*)(intptr_t)>("UnityEngine.Gradient::get_colorSpace_Injected(System.IntPtr)");
    auto set_cs = test_icall<void (*)(intptr_t, int32_t)>(
        "UnityEngine.Gradient::set_colorSpace_Injected(System.IntPtr,UnityEngine.ColorSpace)");
    auto set_keys = test_icall<void (*)(intptr_t, ManagedSpanWrapper*, ManagedSpanWrapper*)>(
        "UnityEngine.Gradient::SetKeys_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto free_native = test_icall<void (*)(void*)>(
        "UnityEngine.Bindings.BindingsAllocator::FreeNativeOwnedMemory(System.Void*)");
    if (!init || !cleanup || !eval || !equals || !get_ck || !set_ck || !get_ak || !set_ak || !get_mode || !set_mode ||
        !get_cs || !set_cs || !set_keys || !free_native)
        return;

    const size_t base_live = gradient_live_count_for_test();
    intptr_t g1 = init();
    intptr_t g2 = init();
    expect(g1 != 0 && g2 != 0 && g1 != g2, "Gradient.Init returns distinct non-zero handles");
    expect(equals(g1, g2), "two default Gradients are equal");

    // Default gradient evaluates to opaque white (1,1,1,1), never transparent black.
    Color c{};
    eval(g1, 0.5f, &c);
    expect_near(c.r, 1.0f, 1e-6f, "default gradient r==1");
    expect_near(c.g, 1.0f, 1e-6f, "default gradient g==1");
    expect_near(c.b, 1.0f, 1e-6f, "default gradient b==1");
    expect_near(c.a, 1.0f, 1e-6f, "default gradient a==1");

    // Unsorted color & alpha keys in Blend mode.
    GradientColorKey cks[3] = {
        {{0.0f, 0.0f, 1.0f, 1.0f}, 1.0f},
        {{1.0f, 0.0f, 0.0f, 1.0f}, 0.0f},
        {{0.0f, 1.0f, 0.0f, 1.0f}, 0.5f},
    };
    GradientAlphaKey aks[2] = {
        {1.0f, 1.0f},
        {0.2f, 0.0f},
    };
    ManagedSpanWrapper ck_span{cks, 3}, ak_span{aks, 2};
    set_keys(g1, &ck_span, &ak_span);
    expect(!equals(g1, g2), "modified gradient no longer equals default");

    eval(g1, 0.0f, &c);
    expect_near(c.r, 1.0f, 1e-5f, "Blend t=0 red");
    expect_near(c.a, 0.2f, 1e-5f, "Blend t=0 alpha");

    eval(g1, 0.25f, &c);
    expect_near(c.r, 0.5f, 1e-5f, "Blend t=0.25 r");
    expect_near(c.g, 0.5f, 1e-5f, "Blend t=0.25 g");
    expect_near(c.b, 0.0f, 1e-5f, "Blend t=0.25 b");
    expect_near(c.a, 0.4f, 1e-5f, "Blend t=0.25 alpha");

    eval(g1, 0.75f, &c);
    expect_near(c.g, 0.5f, 1e-5f, "Blend t=0.75 g");
    expect_near(c.b, 0.5f, 1e-5f, "Blend t=0.75 b");
    expect_near(c.a, 0.8f, 1e-5f, "Blend t=0.75 alpha");

    // Fixed mode: band ending at key.time holds that key's color/alpha.
    set_mode(g1, 1);
    expect_eq(get_mode(g1), 1, "Gradient.mode == Fixed");
    eval(g1, 0.25f, &c);
    expect_near(c.r, 0.0f, 1e-5f, "Fixed t=0.25 picks key at t=0.5 (green)");
    expect_near(c.g, 1.0f, 1e-5f, "Fixed t=0.25 g==1");
    expect_near(c.a, 1.0f, 1e-5f, "Fixed t=0.25 picks alpha key at t=1.0");
    eval(g1, 0.5f, &c);
    expect_near(c.g, 1.0f, 1e-5f, "Fixed t=0.5 still green");
    eval(g1, 0.6f, &c);
    expect_near(c.b, 1.0f, 1e-5f, "Fixed t=0.6 picks key at t=1.0 (blue)");

    // ColorSpace round-trip + BlittableArrayWrapper colorKeys/alphaKeys readback.
    set_cs(g1, 1);
    expect_eq(get_cs(g1), 1, "Gradient.colorSpace == Linear");

    BlittableArrayWrapper out_ck{};
    get_ck(g1, &out_ck);
    expect_eq(out_ck.size, 3, "get_colorKeys returns 3 sorted keys");
    if (out_ck.data && out_ck.size == 3) {
        auto* nom = static_cast<bindings::NativeOwnedMemory*>(out_ck.data);
        auto* arr = static_cast<const GradientColorKey*>(nom->data);
        expect_near(arr[0].time, 0.0f, 1e-6f, "sorted colorKey[0].time == 0");
        expect_near(arr[1].time, 32768.0f / 65535.0f, 1e-6f, "sorted midpoint uses 16-bit gradient time");
        expect_near(arr[2].time, 1.0f, 1e-6f, "sorted colorKey[2].time == 1");
        free_native(out_ck.data);
    }

    BlittableArrayWrapper out_ak{};
    get_ak(g1, &out_ak);
    expect_eq(out_ak.size, 2, "get_alphaKeys returns 2 sorted keys");
    if (out_ak.data && out_ak.size == 2) {
        auto* nom = static_cast<bindings::NativeOwnedMemory*>(out_ak.data);
        auto* arr = static_cast<const GradientAlphaKey*>(nom->data);
        expect_near(arr[0].alpha, 0.2f, 1e-6f, "sorted alphaKey[0].alpha == 0.2");
        expect_near(arr[1].alpha, 1.0f, 1e-6f, "sorted alphaKey[1].alpha == 1.0");
        free_native(out_ak.data);
    }

    // Binary deserialization of a Unity 6000.x (164-byte) Gradient field via assets::read_managed_fields!
    struct ManagedGradientObj {
        FakeObjectHeader hdr;
        intptr_t ptr;
        uint8_t requires_cleanup;
    };
    struct HolderObj {
        FakeObjectHeader hdr;
        Il2CppObject* grad;
    };
    auto cls_grad = std::make_unique<FakeClass>();
    cls_grad->ns = "UnityEngine";
    cls_grad->name = "Gradient";
    cls_grad->instance_size = int32_t(sizeof(ManagedGradientObj));
    cls_grad->type = {IL2CPP_TYPE_CLASS, cls_grad.get()};
    cls_grad->fields = {
        {"m_Ptr", {IL2CPP_TYPE_I, nullptr}, offsetof(ManagedGradientObj, ptr), 0, false},
        {"m_RequiresNativeCleanup", {IL2CPP_TYPE_BOOLEAN, nullptr}, offsetof(ManagedGradientObj, requires_cleanup), 0, false},
    };
    auto cls_holder = std::make_unique<FakeClass>();
    cls_holder->ns = "Test";
    cls_holder->name = "GradientHolder";
    cls_holder->instance_size = int32_t(sizeof(HolderObj));
    cls_holder->type = {IL2CPP_TYPE_CLASS, cls_holder.get()};
    cls_holder->fields = {
        {"grad", {IL2CPP_TYPE_CLASS, cls_grad.get()}, offsetof(HolderObj, grad), kFieldPublic, false},
    };
    std::vector<uint8_t> bin(164, 0);
    Color keys[8]{};
    keys[0] = {1.0f, 0.0f, 0.0f, 0.5f};
    keys[1] = {0.0f, 0.0f, 1.0f, 1.0f};
    uint16_t ct[8] = {0, 65535, 0, 0, 0, 0, 0, 0};
    uint16_t at[8] = {0, 65535, 0, 0, 0, 0, 0, 0};
    std::memcpy(bin.data() + 0, keys, 128);
    std::memcpy(bin.data() + 128, ct, 16);
    std::memcpy(bin.data() + 144, at, 16);
    bin[160] = 0;                 // mode = Blend
    bin[161] = uint8_t(int8_t(0)); // colorSpace = Gamma
    bin[162] = 2;                 // color_count
    bin[163] = 2;                 // alpha_count
    Il2CppObject* holder = heap.alloc_obj(cls_holder.get());
    auto res = assets::read_managed_fields(holder, reinterpret_cast<Il2CppClass*>(cls_holder.get()), bin.data(),
                                           bin.size(), nullptr, "GradientHolder");
    expect(res.complete, "managed_fields deserialized 164-byte Unity 6 Gradient");
    auto* hm = reinterpret_cast<HolderObj*>(holder);
    expect(hm->grad != nullptr, "deserialized Gradient wrapper non-null");
    if (hm->grad) {
        auto* gm = reinterpret_cast<ManagedGradientObj*>(hm->grad);
        expect(gm->ptr != 0 && gm->requires_cleanup == 1, "deserialized Gradient has valid native handle");
        eval(gm->ptr, 0.5f, &c);
        expect_near(c.r, 0.5f, 1e-4f, "deserialized Gradient eval(0.5).r");
        expect_near(c.b, 0.5f, 1e-4f, "deserialized Gradient eval(0.5).b");
        expect_near(c.a, 0.75f, 1e-4f, "deserialized Gradient eval(0.5).a");

        // Clone via clone_managed_fields: produces an independent NativeGradient handle.
        Il2CppObject* cloned_holder = heap.alloc_obj(cls_holder.get());
        assets::ObjectRemap empty_remap;
        assets::clone_managed_fields(holder, cloned_holder, reinterpret_cast<Il2CppClass*>(cls_holder.get()),
                                     empty_remap);
        auto* chm = reinterpret_cast<HolderObj*>(cloned_holder);
        expect(chm->grad != nullptr && chm->grad != hm->grad, "cloned Gradient is a distinct wrapper");
        if (chm->grad) {
            auto* cgm = reinterpret_cast<ManagedGradientObj*>(chm->grad);
            expect(cgm->ptr != 0 && cgm->ptr != gm->ptr && cgm->requires_cleanup == 1,
                   "cloned Gradient owns an independent native handle with cleanup flag");
            expect(equals(cgm->ptr, gm->ptr), "cloned Gradient equals source Gradient");
            cleanup(cgm->ptr);
            flush_graveyard();
            // Cleaning up the clone must leave the source Gradient intact.
            eval(gm->ptr, 0.5f, &c);
            expect_near(c.a, 0.75f, 1e-4f, "source Gradient remains valid after clone cleanup");
        }
        cleanup(gm->ptr);
    }

    // Legacy Unity pre-2022.2 (168-byte) and stripped "0.0.0" AssetBundle Gradient deserialization.
    {
        auto make_sf_bytes = [](const char* ver_str) {
            std::vector<uint8_t> meta;
            for (const char* p = ver_str; *p; ++p) meta.push_back(uint8_t(*p));
            meta.push_back(0);
            auto push_u32 = [&](uint32_t v) {
                for (int i = 0; i < 4; i++) meta.push_back(uint8_t((v >> (8 * i)) & 0xFF));
            };
            push_u32(5);      // platform
            meta.push_back(0);  // enable_type_tree = false
            push_u32(0);      // type_count
            push_u32(0);      // object_count
            push_u32(0);      // script_count
            push_u32(0);      // ext_count
            meta.push_back(0);  // user_info ""
            const uint32_t meta_sz = uint32_t(meta.size());
            const uint32_t total = 20u + meta_sz;
            std::vector<uint8_t> bytes(total, 0);
            auto be32 = [&](size_t off, uint32_t v) {
                bytes[off + 0] = uint8_t((v >> 24) & 0xFF);
                bytes[off + 1] = uint8_t((v >> 16) & 0xFF);
                bytes[off + 2] = uint8_t((v >> 8) & 0xFF);
                bytes[off + 3] = uint8_t(v & 0xFF);
            };
            be32(0, meta_sz);
            be32(4, total);
            be32(8, 17);
            be32(12, total);
            std::memcpy(bytes.data() + 20, meta.data(), meta.size());
            return bytes;
        };
        auto make_legacy_sf = [&](const char* ver_str, const std::string* fallback = nullptr) {
            return serialize::SerializedFile::open(
                std::make_unique<serialize::MemoryFile>(make_sf_bytes(ver_str)), "legacy.assets", nullptr, nullptr,
                fallback);
        };
        auto legacy_sf = make_legacy_sf("2021.3.45f1");
        expect(legacy_sf != nullptr && legacy_sf->unity_version() == "2021.3.45f1",
               "synthetic 2021.3.45f1 SerializedFile opens");
        std::vector<uint8_t> bin168(168, 0);
        Color lkeys[8]{};
        lkeys[0] = {0.0f, 1.0f, 0.0f, 0.25f};
        lkeys[1] = {0.0f, 0.0f, 1.0f, 0.75f};
        uint16_t lct[8] = {0, 65535, 0, 0, 0, 0, 0, 0};
        uint16_t lat[8] = {0, 65535, 0, 0, 0, 0, 0, 0};
        std::memcpy(bin168.data() + 0, lkeys, 128);
        std::memcpy(bin168.data() + 128, lct, 16);
        std::memcpy(bin168.data() + 144, lat, 16);
        int32_t lmode = 1;  // Fixed
        std::memcpy(bin168.data() + 160, &lmode, 4);
        bin168[164] = 2;  // color_count
        bin168[165] = 2;  // alpha_count
        Il2CppObject* lholder = heap.alloc_obj(cls_holder.get());
        auto lres = assets::read_managed_fields(lholder, reinterpret_cast<Il2CppClass*>(cls_holder.get()),
                                                bin168.data(), bin168.size(), legacy_sf.get(), "LegacyGradientHolder");
        expect(lres.complete, "managed_fields deserialized 168-byte Unity 2021 Gradient");
        auto* lhm = reinterpret_cast<HolderObj*>(lholder);
        if (lhm->grad) {
            auto* lgm = reinterpret_cast<ManagedGradientObj*>(lhm->grad);
            expect_eq(get_mode(lgm->ptr), 1, "legacy 168-byte Gradient preserved Fixed mode");
            expect_eq(get_cs(lgm->ptr), -1, "legacy 168-byte Gradient defaults colorSpace to Uninitialized (-1)");
            eval(lgm->ptr, 0.5f, &c);
            expect_near(c.b, 1.0f, 1e-4f, "legacy 168-byte Fixed Gradient eval(0.5) picks second key");
            expect_near(c.a, 0.75f, 1e-4f, "legacy 168-byte Fixed Gradient alpha");
            cleanup(lgm->ptr);
        }

        // Stripped "0.0.0" SerializedFile mounted in a Unity 6 AssetDatabase (globalgamemanagers = 6000.0.61f1)
        // must read the 164-byte Unity 2022.2+/6000.x Gradient layout (with m_ColorSpace), never overflowing.
        struct LocalMemFS : serialize::IFileSystem {
            std::unordered_map<std::string, std::vector<uint8_t>> files;
            std::unique_ptr<serialize::IFile> open(const std::string& p) override {
                std::string k = p;
                for (char& ch : k)
                    if (ch == '\\') ch = '/';
                auto it = files.find(k);
                if (it == files.end()) return nullptr;
                return std::make_unique<serialize::MemoryFile>(it->second);
            }
        } local_fs;
        local_fs.files["data/globalgamemanagers"] = make_sf_bytes("6000.0.61f1");
        // Build an uncompressed UnityFS bundle containing a stripped "0.0.0" CAB member.
        std::vector<uint8_t> cab_bytes = make_sf_bytes("0.0.0");
        auto build_uncompressed_bundle = [&](const std::string& entry_name, const std::vector<uint8_t>& data) {
            std::vector<uint8_t> out;
            auto push_cstr = [&](std::vector<uint8_t>& v, const std::string& s) {
                v.insert(v.end(), s.begin(), s.end());
                v.push_back(0);
            };
            auto push_be16 = [&](std::vector<uint8_t>& v, uint16_t x) {
                v.push_back(uint8_t(x >> 8));
                v.push_back(uint8_t(x));
            };
            auto push_be32 = [&](std::vector<uint8_t>& v, uint32_t x) {
                for (int s = 24; s >= 0; s -= 8) v.push_back(uint8_t(x >> s));
            };
            auto push_be64 = [&](std::vector<uint8_t>& v, uint64_t x) {
                for (int s = 56; s >= 0; s -= 8) v.push_back(uint8_t(x >> s));
            };
            std::vector<uint8_t> binfo;
            binfo.insert(binfo.end(), 16, 0);          // hash
            push_be32(binfo, 1);                       // 1 block
            push_be32(binfo, uint32_t(data.size()));   // uncompressed
            push_be32(binfo, uint32_t(data.size()));   // compressed (none)
            push_be16(binfo, 0);                       // flags = uncompressed
            push_be32(binfo, 1);                       // 1 entry
            push_be64(binfo, 0);                       // offset
            push_be64(binfo, uint64_t(data.size()));   // size
            push_be32(binfo, 4);                       // flags = serialized file
            push_cstr(binfo, entry_name);

            push_cstr(out, "UnityFS");
            push_be32(out, 6);
            push_cstr(out, "5.x.x");
            push_cstr(out, "0.0.0");
            const size_t size_pos = out.size();
            push_be64(out, 0);                         // placeholder total size
            push_be32(out, uint32_t(binfo.size()));    // compressed blocks info
            push_be32(out, uint32_t(binfo.size()));    // uncompressed blocks info
            push_be32(out, 0x40u);                     // flags: uncompressed, info at start
            out.insert(out.end(), binfo.begin(), binfo.end());
            out.insert(out.end(), data.begin(), data.end());
            const uint64_t total = out.size();
            for (int i = 0; i < 8; ++i) out[size_pos + size_t(i)] = uint8_t(total >> (56 - 8 * i));
            return out;
        };
        auto stripped_bundle = serialize::Bundle::open(
            std::make_shared<serialize::MemoryFile>(build_uncompressed_bundle("CAB-stripped-grad", cab_bytes)));
        expect(stripped_bundle != nullptr, "synthetic stripped Gradient bundle opens");
        serialize::AssetDatabase local_db(local_fs, "data", "schemas");
        local_db.mount_bundle(stripped_bundle);
        serialize::SerializedFile* stripped_sf = local_db.file("CAB-stripped-grad");
        expect(stripped_sf != nullptr, "stripped 0.0.0 CAB opens via AssetDatabase");
        if (stripped_sf) {
            expect_eq(stripped_sf->unity_version(), std::string("0.0.0"), "mounted CAB raw version is 0.0.0");
            expect_eq(stripped_sf->effective_unity_version(), std::string("6000.0.61f1"),
                      "mounted CAB effective version resolves from globalgamemanagers");
            // Build a 164-byte Unity 6 Gradient with m_ColorSpace = Linear (1) and m_Mode = Blend (0).
            std::vector<uint8_t> bin164 = bin;
            bin164[160] = 0;                 // mode = Blend
            bin164[161] = uint8_t(int8_t(1)); // colorSpace = Linear
            bin164[162] = 2;                 // color_count
            bin164[163] = 2;                 // alpha_count
            Il2CppObject* sholder = heap.alloc_obj(cls_holder.get());
            auto sres = assets::read_managed_fields(sholder, reinterpret_cast<Il2CppClass*>(cls_holder.get()),
                                                    bin164.data(), bin164.size(), stripped_sf,
                                                    "StrippedBundleGradientHolder");
            expect(sres.complete && sres.error.empty(),
                   "stripped 0.0.0 Unity 6 bundle deserializes 164-byte Gradient without running past end");
            auto* shm = reinterpret_cast<HolderObj*>(sholder);
            if (shm->grad) {
                auto* sgm = reinterpret_cast<ManagedGradientObj*>(shm->grad);
                expect_eq(get_mode(sgm->ptr), 0, "stripped Unity 6 Gradient preserved mode");
                expect_eq(get_cs(sgm->ptr), 1, "stripped Unity 6 Gradient preserved Linear colorSpace");
                eval(sgm->ptr, 0.5f, &c);
                expect_near(c.r, 0.5f, 1e-4f, "stripped Unity 6 Gradient eval(0.5).r");
                expect_near(c.a, 0.75f, 1e-4f, "stripped Unity 6 Gradient eval(0.5).a");
                cleanup(sgm->ptr);
            }
        }

        // Stripped "0.0.0" SerializedFile opened WITHOUT any fallback must still default to 164-byte Unity 2022.2+ layout.
        {
            auto no_fb_sf = make_legacy_sf("0.0.0");
            expect(no_fb_sf != nullptr && no_fb_sf->effective_unity_version() == "0.0.0",
                   "stripped 0.0.0 without fallback opens");
            Il2CppObject* nfholder = heap.alloc_obj(cls_holder.get());
            auto nfres = assets::read_managed_fields(nfholder, reinterpret_cast<Il2CppClass*>(cls_holder.get()),
                                                     bin.data(), bin.size(), no_fb_sf.get(),
                                                     "StrippedNoFallbackGradientHolder");
            expect(nfres.complete && nfres.error.empty(),
                   "stripped 0.0.0 without fallback defaults to 164-byte Unity 2022.2+ Gradient layout");
            auto* nfhm = reinterpret_cast<HolderObj*>(nfholder);
            if (nfhm->grad) {
                auto* nfgm = reinterpret_cast<ManagedGradientObj*>(nfhm->grad);
                expect_eq(get_cs(nfgm->ptr), 0, "no-fallback stripped Gradient read Gamma colorSpace");
                cleanup(nfgm->ptr);
            }
        }

        // Stripped "0.0.0" SerializedFile opened WITH a legacy 2021.3.45f1 fallback reads the 168-byte layout.
        {
            const std::string legacy_fb = "2021.3.45f1";
            auto legacy_fb_sf = make_legacy_sf("0.0.0", &legacy_fb);
            expect(legacy_fb_sf != nullptr && legacy_fb_sf->effective_unity_version() == legacy_fb,
                   "stripped 0.0.0 with legacy fallback resolves to 2021.3.45f1");
            Il2CppObject* lfholder = heap.alloc_obj(cls_holder.get());
            auto lfres = assets::read_managed_fields(lfholder, reinterpret_cast<Il2CppClass*>(cls_holder.get()),
                                                     bin168.data(), bin168.size(), legacy_fb_sf.get(),
                                                     "StrippedLegacyFallbackGradientHolder");
            expect(lfres.complete && lfres.error.empty(),
                   "stripped 0.0.0 with legacy 2021.3 fallback deserializes 168-byte Gradient");
            auto* lfhm = reinterpret_cast<HolderObj*>(lfholder);
            if (lfhm->grad) {
                auto* lfgm = reinterpret_cast<ManagedGradientObj*>(lfhm->grad);
                expect_eq(get_mode(lfgm->ptr), 1, "stripped legacy-fallback Gradient preserved Fixed mode");
                expect_eq(get_cs(lfgm->ptr), -1, "stripped legacy-fallback Gradient colorSpace is -1");
                cleanup(lfgm->ptr);
            }
        }
    }

    cleanup(g1);
    cleanup(g2);
    flush_graveyard();
    expect_eq(gradient_live_count_for_test(), base_live, "all test Gradients freed cleanly");
    eval(g1, 0.5f, &c);
    expect_near(c.a, 0.0f, 1e-6f, "destroyed Gradient handle returns zero safely");
}

// --- Test 4: Object::ForceLoadFromInstanceID (EntityId&) ----------------------------------

void test_force_load_entity_id() {
    auto force_eid = test_icall<intptr_t (*)(const int32_t*)>(
        "UnityEngine.Object::ForceLoadFromInstanceID_Injected(UnityEngine.EntityId&)");
    auto force_i32 = test_icall<intptr_t (*)(int32_t)>(
        "UnityEngine.Object::ForceLoadFromInstanceID_Injected(System.Int32)");
    auto force_dir = test_icall<Il2CppObject* (*)(int32_t)>(
        "UnityEngine.Object::ForceLoadFromInstanceID(System.Int32)");
    if (!force_eid || !force_i32 || !force_dir) return;

    Sprite sp;
    struct FakeWrap {
        FakeObjectHeader hdr;
        intptr_t cached_ptr;
    } wrap{};
    auto* wrap_obj = reinterpret_cast<Il2CppObject*>(&wrap);
    managed::bind_wrapper(&sp, wrap_obj);

    const int32_t id = sp.instance_id;
    expect(id != 0, "Sprite has non-zero instance_id");
    expect(force_eid(&id) == reinterpret_cast<intptr_t>(wrap_obj), "ForceLoadFromInstanceID(EntityId&) finds live sprite");
    expect(force_i32(id) == reinterpret_cast<intptr_t>(wrap_obj), "ForceLoadFromInstanceID(Int32) finds live sprite");
    expect(force_dir(id) == wrap_obj, "ForceLoadFromInstanceID direct returns wrapper");

    const int32_t zero = 0, missing = 99999999;
    expect(force_eid(&zero) == 0 && force_eid(&missing) == 0 && force_eid(nullptr) == 0,
           "ForceLoadFromInstanceID(EntityId&) returns 0 for 0/missing/null");
}

// --- Test 5: Input.anyKey & Input.anyKeyDown ----------------------------------------------

void test_input_any_key() {
    auto any_key = test_icall<bool (*)()>("UnityEngine.Input::get_anyKey()");
    auto any_key_down = test_icall<bool (*)()>("UnityEngine.Input::get_anyKeyDown()");
    if (!any_key || !any_key_down) return;

    input::reset_input_axes();
    input::begin_frame(0, 1.0f / 60.0f);
    expect(!any_key() && !any_key_down(), "no keys pressed -> anyKey and anyKeyDown false");

    // Keyboard press -> held -> release.
    input::key_event(32 /* Space */, true);
    input::begin_frame(1, 1.0f / 60.0f);
    expect(any_key() && any_key_down(), "key press frame -> both anyKey and anyKeyDown true");

    input::begin_frame(2, 1.0f / 60.0f);
    expect(any_key() && !any_key_down(), "key held frame -> anyKey true, anyKeyDown false");

    input::key_event(32, false);
    input::begin_frame(3, 1.0f / 60.0f);
    expect(!any_key() && !any_key_down(), "key release frame -> both false");

    // Mouse button press.
    input::key_event(input::key::Mouse0, true);
    input::begin_frame(4, 1.0f / 60.0f);
    expect(any_key() && any_key_down(), "mouse button press -> anyKey and anyKeyDown true");
    input::key_event(input::key::Mouse0, false);
    input::begin_frame(5, 1.0f / 60.0f);
    expect(!any_key() && !any_key_down(), "mouse button release -> both false");

    // Joystick button press.
    input::joystick_connect(1, "TestPad");
    input::joystick_button(1, 0, true);
    input::begin_frame(6, 1.0f / 60.0f);
    expect(any_key() && any_key_down(), "joystick button press -> anyKey and anyKeyDown true");
    input::joystick_button(1, 0, false);
    input::begin_frame(7, 1.0f / 60.0f);
    expect(!any_key() && !any_key_down(), "joystick button release -> both false");
    input::joystick_connect(1, "");
}

// --- Test 6: UnsafeUtility ----------------------------------------------------------------

void test_unsafe_utility() {
    auto malloc_t5 = test_icall<void* (*)(int64_t, int32_t, int32_t, int32_t, intptr_t)>(
        "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MallocTracked(System.Int64,System.Int32,Unity.Collections.Allocator,System.Int32,System.IntPtr)");
    auto malloc_t4 = test_icall<void* (*)(int64_t, int32_t, int32_t, int32_t)>(
        "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MallocTracked(System.Int64,System.Int32,Unity.Collections.Allocator,System.Int32)");
    auto malloc_4 = test_icall<void* (*)(int64_t, int32_t, int32_t, intptr_t)>(
        "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::Malloc(System.Int64,System.Int32,Unity.Collections.Allocator,System.IntPtr)");
    auto malloc_fn = test_icall<void* (*)(int64_t, int32_t, int32_t)>(
        "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::Malloc(System.Int64,System.Int32,Unity.Collections.Allocator)");
    auto free_t = test_icall<void (*)(void*, int32_t)>(
        "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::FreeTracked(System.Void*,Unity.Collections.Allocator)");
    auto free_fn = test_icall<void (*)(void*, int32_t)>(
        "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::Free(System.Void*,Unity.Collections.Allocator)");
    auto memcpy_fn = test_icall<void (*)(void*, void*, int64_t)>(
        "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemCpy(System.Void*,System.Void*,System.Int64)");
    auto memmove_fn = test_icall<void (*)(void*, void*, int64_t)>(
        "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemMove(System.Void*,System.Void*,System.Int64)");
    auto memset_fn = test_icall<void (*)(void*, uint8_t, int64_t)>(
        "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemSet(System.Void*,System.Byte,System.Int64)");
    auto memcmp_fn = test_icall<int32_t (*)(void*, void*, int64_t)>(
        "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemCmp(System.Void*,System.Void*,System.Int64)");
    if (!malloc_t5 || !malloc_t4 || !malloc_4 || !malloc_fn || !free_t || !free_fn || !memcpy_fn || !memmove_fn ||
        !memset_fn || !memcmp_fn)
        return;

    const int32_t aligns[] = {1, 4, 8, 16, 32, 64, 128};
    for (int32_t a : aligns) {
        void* p = malloc_t5(256, a, 2, 0, 0);
        expect(p != nullptr, "MallocTracked(5-arg) non-null");
        expect((reinterpret_cast<uintptr_t>(p) % size_t(a)) == 0, "MallocTracked honors alignment");
        memset_fn(p, 0xAB, 256);
        void* q = malloc_t4(256, a, 2, 0);
        memcpy_fn(q, p, 256);
        expect_eq(memcmp_fn(p, q, 256), 0, "MemSet + MemCpy + MemCmp match");
        free_t(p, 2);
        free_fn(q, 2);
    }

    // Unity 6000.3 4-arg Malloc overload.
    void* m4 = malloc_4(64, 32, 2, 0);
    expect(m4 != nullptr && (reinterpret_cast<uintptr_t>(m4) % 32u) == 0, "Malloc(4-arg) honors 32-byte alignment");
    free_fn(m4, 2);

    // Invalid size / 64-bit overflow and invalid alignment rejection.
    expect(malloc_fn(-1, 16, 2) == nullptr, "Malloc rejects negative size");
    expect(malloc_fn(std::numeric_limits<int64_t>::max(), 16, 2) == nullptr, "Malloc rejects INT64_MAX size");
    expect(malloc_fn(64, 0, 2) == nullptr, "Malloc rejects alignment 0");
    expect(malloc_fn(64, -8, 2) == nullptr, "Malloc rejects negative alignment");
    expect(malloc_fn(64, 3, 2) == nullptr, "Malloc rejects non-power-of-two alignment 3");
    expect(malloc_fn(64, 6, 2) == nullptr, "Malloc rejects non-power-of-two alignment 6");
    expect(malloc_fn(64, 1 << 25, 2) == nullptr, "Malloc rejects oversized alignment");

    // Zero-size allocation and overlapping MemMove + negative size safety.
    void* z = malloc_fn(0, 16, 2);
    expect(z != nullptr, "Malloc(0) returns valid pointer");
    free_t(z, 2);
    free_t(nullptr, 2);

    uint8_t buf[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    memmove_fn(buf + 2, buf, 6);
    expect(buf[2] == 1 && buf[3] == 2 && buf[7] == 6, "overlapping MemMove preserves data");
    memcpy_fn(buf, buf, -4);
    memmove_fn(buf, buf, -4);
    memset_fn(buf, 0xFF, -4);
    expect_eq(memcmp_fn(buf, buf + 1, -4), 0, "MemCmp negative size returns 0 safely");
    expect(buf[0] == 1, "negative-size MemSet/MemCpy did not touch buffer");
}

// --- Test 7: Sprite.GetPhysicsShapeCount & m_PhysicsShape binary load ---------------------

void test_sprite_physics_shape() {
    auto count_inj = test_icall<int32_t (*)(intptr_t)>("UnityEngine.Sprite::GetPhysicsShapeCount_Injected(System.IntPtr)");
    auto pt_inj = test_icall<int32_t (*)(intptr_t, int32_t)>(
        "UnityEngine.Sprite::Internal_GetPhysicsShapePointCount_Injected(System.IntPtr,System.Int32)");
    auto pt_dir = test_icall<int32_t (*)(Il2CppObject*, int32_t)>(
        "UnityEngine.Sprite::Internal_GetPhysicsShapePointCount(System.Int32)");
    if (!count_inj || !pt_inj || !pt_dir) return;

    Sprite sp;
    expect_eq(count_inj(reinterpret_cast<intptr_t>(&sp)), 0, "empty Sprite has 0 physics shapes");
    sp.physics_shapes.push_back({{0, 0}, {1, 0}, {1, 1}, {0, 1}});
    sp.physics_shapes.push_back({{2, 0}, {3, 0}, {2.5f, 1}});
    expect_eq(count_inj(reinterpret_cast<intptr_t>(&sp)), 2, "Sprite.GetPhysicsShapeCount == 2");
    expect_eq(pt_inj(reinterpret_cast<intptr_t>(&sp), 0), 4, "shape 0 has 4 points");
    expect_eq(pt_inj(reinterpret_cast<intptr_t>(&sp), 1), 3, "shape 1 has 3 points");
    expect_eq(pt_inj(reinterpret_cast<intptr_t>(&sp), 5), 0, "out-of-range shape returns 0");

    // Unity 2020 direct Internal_GetPhysicsShapePointCount.
    struct Wrap { FakeObjectHeader hdr; intptr_t cached_ptr; } sw{};
    managed::bind_wrapper(&sp, reinterpret_cast<Il2CppObject*>(&sw));
    expect_eq(pt_dir(reinterpret_cast<Il2CppObject*>(&sw), 0), 4, "direct Internal_GetPhysicsShapePointCount(0) == 4");

    // Binary deserialization of Sprite.m_PhysicsShape from a synthetic format-17 SerializedFile.
    {
        struct NodeSpec {
            uint8_t level;
            const char* type;
            const char* name;
            int32_t size;
            uint32_t meta;
        };
        const NodeSpec nodes[] = {
            {0, "Sprite", "Base", -1, 0},
            {1, "string", "m_Name", -1, 0},
            {2, "Array", "Array", -1, 0x4000},
            {3, "int", "size", 4, 0},
            {3, "char", "data", 1, 0},
            {1, "vector", "m_PhysicsShape", -1, 0},
            {2, "Array", "Array", -1, 0x4000},
            {3, "int", "size", 4, 0},
            {3, "vector", "data", -1, 0},
            {4, "Array", "Array", -1, 0x4000},
            {5, "int", "size", 4, 0},
            {5, "Vector2f", "data", 8, 0},
            {6, "float", "x", 4, 0},
            {6, "float", "y", 4, 0},
        };
        std::string strbuf;
        auto add_str = [&](const char* s) -> uint32_t {
            uint32_t off = uint32_t(strbuf.size());
            strbuf.append(s);
            strbuf.push_back('\0');
            return off;
        };
        std::vector<uint32_t> type_offs, name_offs;
        for (const auto& n : nodes) {
            type_offs.push_back(add_str(n.type));
            name_offs.push_back(add_str(n.name));
        }

        // Encode Sprite payload: m_Name="PolyTile", m_PhysicsShape=[4 pts, 3 pts].
        std::vector<uint8_t> payload;
        auto pu32 = [&](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; i++) b.push_back(uint8_t((v >> (8 * i)) & 0xFF));
        };
        auto pu16 = [&](std::vector<uint8_t>& b, uint16_t v) {
            b.push_back(uint8_t(v & 0xFF));
            b.push_back(uint8_t((v >> 8) & 0xFF));
        };
        auto pf32 = [&](std::vector<uint8_t>& b, float f) {
            uint32_t u = 0;
            std::memcpy(&u, &f, 4);
            pu32(b, u);
        };
        const char* sname = "PolyTile";
        pu32(payload, uint32_t(std::strlen(sname)));
        payload.insert(payload.end(), sname, sname + std::strlen(sname));  // 8 bytes -> 4-aligned
        pu32(payload, 2);  // 2 shapes
        // Shape 0: 4 points
        pu32(payload, 4);
        const float s0[8] = {-0.5f, -0.5f, 0.5f, -0.5f, 0.5f, 0.5f, -0.5f, 0.5f};
        for (float f : s0) pf32(payload, f);
        // Shape 1: 3 points
        pu32(payload, 3);
        const float s1[6] = {0.0f, 0.0f, 1.0f, 0.0f, 0.5f, 1.0f};
        for (float f : s1) pf32(payload, f);

        std::vector<uint8_t> meta;
        const char* ver = "6000.0.60f1";
        meta.insert(meta.end(), ver, ver + std::strlen(ver) + 1);
        pu32(meta, 5);    // platform
        meta.push_back(1);  // enable_type_tree = true
        pu32(meta, 1);    // type_count = 1
        // Type 0: class_id = 213 (Sprite), is_stripped = 0, script_type_index = -1, hash[16] = 0
        pu32(meta, 213);
        meta.push_back(0);
        pu16(meta, 0xFFFF);
        meta.insert(meta.end(), 16, 0);
        // TypeTree blob (format 17: 24 bytes per node)
        pu32(meta, uint32_t(std::size(nodes)));
        pu32(meta, uint32_t(strbuf.size()));
        for (size_t i = 0; i < std::size(nodes); i++) {
            pu16(meta, 1);              // version
            meta.push_back(nodes[i].level);
            meta.push_back(0);          // type_flags
            pu32(meta, type_offs[i]);
            pu32(meta, name_offs[i]);
            pu32(meta, uint32_t(nodes[i].size));
            pu32(meta, uint32_t(i));    // index
            pu32(meta, nodes[i].meta);
        }
        meta.insert(meta.end(), strbuf.begin(), strbuf.end());
        // Object table: 1 object at offset 0
        pu32(meta, 1);
        while ((20 + meta.size()) % 4 != 0) meta.push_back(0);  // align(4) for path_id
        pu32(meta, 42); pu32(meta, 0);            // path_id = 42
        pu32(meta, 0);                            // byte_start = 0
        pu32(meta, uint32_t(payload.size()));     // byte_size
        pu32(meta, 0);                            // type_index = 0
        pu32(meta, 0);                            // script_count = 0
        pu32(meta, 0);                            // ext_count = 0
        meta.push_back(0);                        // user_info ""

        const uint32_t meta_sz = uint32_t(meta.size());
        uint32_t data_off = (20u + meta_sz + 15u) & ~15u;
        const uint32_t total = data_off + uint32_t(payload.size());
        std::vector<uint8_t> bytes(total, 0);
        auto be32 = [&](size_t off, uint32_t v) {
            bytes[off + 0] = uint8_t((v >> 24) & 0xFF);
            bytes[off + 1] = uint8_t((v >> 16) & 0xFF);
            bytes[off + 2] = uint8_t((v >> 8) & 0xFF);
            bytes[off + 3] = uint8_t(v & 0xFF);
        };
        be32(0, meta_sz);
        be32(4, total);
        be32(8, 17);
        be32(12, data_off);
        std::memcpy(bytes.data() + 20, meta.data(), meta.size());
        std::memcpy(bytes.data() + data_off, payload.data(), payload.size());

        std::string err;
        auto sf = serialize::SerializedFile::open(std::make_unique<serialize::MemoryFile>(std::move(bytes)),
                                                  "sprite_phys.assets", nullptr, &err);
        expect(sf != nullptr && sf->objects().size() == 1, "synthetic Sprite SerializedFile opens (" + err + ")");
        if (sf && sf->objects().size() == 1) {
            FakeClass fake_uobj;
            fake_uobj.ns = "UnityEngine";
            fake_uobj.name = "Object";
            Il2CppClass* prev_uobj = managed::classes.object;
            managed::classes.object = reinterpret_cast<Il2CppClass*>(&fake_uobj);
            Object* loaded = assets::load(serialize::ObjectHandle{sf.get(), &sf->objects()[0]});
            managed::classes.object = prev_uobj;
            auto* lsp = fast_object_cast<Sprite>(loaded);
            expect(lsp != nullptr, "assets::load deserialized synthetic Sprite");
            if (lsp) {
                const intptr_t lh = reinterpret_cast<intptr_t>(lsp);
                expect_eq(count_inj(lh), 2, "deserialized Sprite.m_PhysicsShape count == 2");
                expect_eq(pt_inj(lh, 0), 4, "deserialized Sprite physics shape 0 has 4 points");
                expect_eq(pt_inj(lh, 1), 3, "deserialized Sprite physics shape 1 has 3 points");
                expect_near(lsp->physics_shapes[0][0].x, -0.5f, 1e-6f, "deserialized physics shape[0][0].x");
                expect_near(lsp->physics_shapes[1][2].y, 1.0f, 1e-6f, "deserialized physics shape[1][2].y");
                assets::forget_object(lsp);
                delete lsp;
            }
        }
    }
}

// --- Test 8: Tilemap.Internal_GetUsedTilesNonAlloc ----------------------------------------

void test_tilemap_used_tiles(MockHeap& heap) {
    auto used_count = test_icall<int32_t (*)(intptr_t)>(
        "UnityEngine.Tilemaps.Tilemap::GetUsedTilesCount_Injected(System.IntPtr)");
    auto used_non_alloc = test_icall<int32_t (*)(intptr_t, Il2CppArray*)>(
        "UnityEngine.Tilemaps.Tilemap::Internal_GetUsedTilesNonAlloc_Injected(System.IntPtr,UnityEngine.Object[])");
    if (!used_count || !used_non_alloc) return;

    Tilemap tm;
    Placeholder tile_a, tile_b;
    struct Wrap { FakeObjectHeader hdr; intptr_t cached_ptr; } wa{}, wb{};
    managed::bind_wrapper(&tile_a, reinterpret_cast<Il2CppObject*>(&wa));
    managed::bind_wrapper(&tile_b, reinterpret_cast<Il2CppObject*>(&wb));

    Tilemap::CellData cd{};
    tm.set_cell({0, 0, 0}, &tile_a, cd);
    tm.set_cell({1, 0, 0}, &tile_a, cd);  // duplicate tile_a
    tm.set_cell({2, 0, 0}, &tile_b, cd);
    // Simulate duplicate asset-table entries referencing the same resolved tile asset Object*.
    const uint32_t dup_slot = uint32_t(tm.assets.size());
    tm.assets.push_back(tile_a.instance_id);
    Tilemap::Tile extra{};
    extra.pos = {3, 0, 0};
    extra.asset = dup_slot;
    tm.tiles.push_back(extra);

    expect_eq(used_count(reinterpret_cast<intptr_t>(&tm)), 2,
              "GetUsedTilesCount deduplicates duplicate asset-table slots by resolved Object*");

    auto cls_obj = std::make_unique<FakeClass>();
    cls_obj->array_elem_size = int(sizeof(void*));
    Il2CppArray* arr = heap.alloc_arr(cls_obj.get(), 4);
    const int32_t written = used_non_alloc(reinterpret_cast<intptr_t>(&tm), arr);
    expect_eq(written, 2, "Internal_GetUsedTilesNonAlloc deduplicates duplicate asset-table slots");
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(arr));
    expect(slots[0] == reinterpret_cast<Il2CppObject*>(&wa) && slots[1] == reinterpret_cast<Il2CppObject*>(&wb),
           "Internal_GetUsedTilesNonAlloc populates unique tile wrappers");

    // Respects smaller buffer capacity.
    Il2CppArray* small_arr = heap.alloc_arr(cls_obj.get(), 1);
    expect_eq(used_non_alloc(reinterpret_cast<intptr_t>(&tm), small_arr), 1, "respects small buffer capacity");
}

// --- Test 9: Mesh.GetLodCount / GetIndicesImpl / GetTrianglesImpl -------------------------

void test_mesh_readback() {
    auto lod_count = test_icall<int32_t (*)(intptr_t)>("UnityEngine.Mesh::GetLodCount_Injected(System.IntPtr)");
    auto get_idx = test_icall<void (*)(intptr_t, int32_t, bool, int32_t, BlittableArrayWrapper*)>(
        "UnityEngine.Mesh::GetIndicesImpl_Injected(System.IntPtr,System.Int32,System.Boolean,System.Int32,UnityEngine.Bindings.BlittableArrayWrapper&)");
    auto get_tris = test_icall<void (*)(intptr_t, int32_t, bool, int32_t, BlittableArrayWrapper*)>(
        "UnityEngine.Mesh::GetTrianglesImpl_Injected(System.IntPtr,System.Int32,System.Boolean,System.Int32,UnityEngine.Bindings.BlittableArrayWrapper&)");
    auto free_native = test_icall<void (*)(void*)>(
        "UnityEngine.Bindings.BindingsAllocator::FreeNativeOwnedMemory(System.Void*)");
    if (!lod_count || !get_idx || !get_tris || !free_native) return;

    Mesh m;
    const intptr_t mh = reinterpret_cast<intptr_t>(&m);
    expect_eq(lod_count(mh), 1, "Mesh.GetLodCount == 1");
    expect_eq(lod_count(0), 0, "null Mesh.GetLodCount == 0");

    Vector3 verts[16]{};
    verts[0] = {0, 0, 0};
    verts[1] = {1, 0, 0};
    verts[2] = {1, 1, 0};
    verts[3] = {0, 1, 0};
    m.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(verts), 16);
    m.set_submesh_count(3);
    const uint32_t tri_idx[3] = {0, 1, 2};
    const uint32_t quad_idx[4] = {0, 1, 2, 3};
    const uint32_t line_idx[2] = {0, 3};
    m.set_indices(0, 0 /* Triangles */, tri_idx, 3, false, 10);
    m.set_indices(1, 2 /* Quads */, quad_idx, 4, false, 0);
    m.set_indices(2, 3 /* Lines */, line_idx, 2, false, 0);

    auto read_vec = [&](BlittableArrayWrapper& w) {
        std::vector<int32_t> out;
        if (w.data && w.size > 0) {
            auto* nom = static_cast<bindings::NativeOwnedMemory*>(w.data);
            auto* p = static_cast<const int32_t*>(nom->data);
            out.assign(p, p + w.size);
            free_native(w.data);
        }
        return out;
    };

    // GetIndices submesh 0 with applyBaseVertex=true vs false.
    BlittableArrayWrapper w{};
    get_idx(mh, 0, true, 0, &w);
    auto v = read_vec(w);
    expect(v.size() == 3 && v[0] == 10 && v[1] == 11 && v[2] == 12, "GetIndices(0, applyBaseVertex=true)");

    get_idx(mh, 0, false, 0, &w);
    v = read_vec(w);
    expect(v.size() == 3 && v[0] == 0 && v[1] == 1 && v[2] == 2, "GetIndices(0, applyBaseVertex=false)");

    // GetIndices submesh 1 keeps quad indices; GetTriangles triangulates quad into 2 triangles!
    get_idx(mh, 1, true, 0, &w);
    v = read_vec(w);
    expect(v.size() == 4 && v[3] == 3, "GetIndices(quad) preserves 4 quad indices");

    get_tris(mh, 1, true, 0, &w);
    v = read_vec(w);
    expect(v.size() == 6 && v[0] == 0 && v[1] == 1 && v[2] == 2 && v[3] == 0 && v[4] == 2 && v[5] == 3,
           "GetTriangles(quad) triangulates to (0,1,2,0,2,3)");

    // GetTriangles(submesh=-1) concatenates triangles + triangulated quads and skips lines.
    get_tris(mh, -1, false, 0, &w);
    v = read_vec(w);
    expect(v.size() == 9, "GetTriangles(-1) concatenates submesh 0 (3) + submesh 1 (6), skips lines");

    // submesh < -1 (e.g. -2) is rejected as out-of-range (only -1 means all submeshes).
    get_idx(mh, -2, true, 0, &w);
    expect(w.size == 0 && w.update_flags == bindings::BlittableUpdateFlags::kDataIsEmpty,
           "GetIndices(-2) rejected as out-of-range");
    get_tris(mh, -2, true, 0, &w);
    expect(w.size == 0 && w.update_flags == bindings::BlittableUpdateFlags::kDataIsEmpty,
           "GetTriangles(-2) rejected as out-of-range");

    // Non-readable mesh returns empty BlittableArrayWrapper.
    m.readable = false;
    get_tris(mh, 0, true, 0, &w);
    expect(w.size == 0 && w.update_flags == bindings::BlittableUpdateFlags::kDataIsEmpty,
           "non-readable mesh returns kDataIsEmpty");
}

// --- Test 10: GameObject.isStatic & RenderTexture.depth -----------------------------------

void test_is_static_and_rt_depth() {
    auto get_static = test_icall<bool (*)(intptr_t)>("UnityEngine.GameObject::get_isStatic_Injected(System.IntPtr)");
    auto set_static = test_icall<void (*)(intptr_t, bool)>(
        "UnityEngine.GameObject::set_isStatic_Injected(System.IntPtr,System.Boolean)");
    auto get_depth = test_icall<int32_t (*)(intptr_t)>("UnityEngine.RenderTexture::get_depth_Injected(System.IntPtr)");
    auto set_depth = test_icall<void (*)(intptr_t, int32_t)>(
        "UnityEngine.RenderTexture::set_depth_Injected(System.IntPtr,System.Int32)");
    if (!get_static || !set_static || !get_depth || !set_depth) return;

    GameObject* go = player::create_game_object("StaticTest");
    const intptr_t gh = reinterpret_cast<intptr_t>(go);
    expect(!get_static(gh), "new GameObject.isStatic defaults to false");
    set_static(gh, true);
    expect(get_static(gh), "GameObject.isStatic reads true after set");
    Object* clone = player::instantiate(go);
    expect(clone != nullptr && get_static(reinterpret_cast<intptr_t>(clone)), "Instantiate preserves isStatic");
    set_static(gh, false);
    expect(!get_static(gh), "GameObject.isStatic reads false after clear");
    player::destroy_immediate(clone);
    player::destroy_immediate(go);

    RenderTexture rt;
    const intptr_t rth = reinterpret_cast<intptr_t>(&rt);
    set_depth(rth, 0);
    expect_eq(get_depth(rth), 0, "RenderTexture.depth == 0");
    set_depth(rth, 16);
    expect_eq(get_depth(rth), 16, "RenderTexture.depth == 16");
    set_depth(rth, 24);
    expect_eq(get_depth(rth), 24, "RenderTexture.depth == 24");
}

}  // namespace

RADICAL_TEST_MAIN() {
    MockHeap heap;
    install_mock_il2cpp(&heap);

    test_json_utility(heap);
    test_smooth_delta_time();
    test_gradient(heap);
    test_force_load_entity_id();
    test_input_any_key();
    test_unsafe_utility();
    test_sprite_physics_shape();
    test_tilemap_used_tiles(heap);
    test_mesh_readback();
    test_is_static_and_rt_depth();

    return radical::test::summary("icall_gaps");
}
