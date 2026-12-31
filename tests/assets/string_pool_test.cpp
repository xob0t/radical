// Unit tests for managed_fields string deduplication and empty-container rules (#276):
// - utf8_equals_utf16: ASCII, 2/3/4-byte UTF-8 (including surrogate pairs), embedded NUL, invalid UTF-8.
// - Standalone read_managed_fields on a >= 512-byte blob creates no string pool, GCHandle, or string[].
// - Inside StringPoolScope, duplicate serialized strings share one Il2CppString*, distinct strings do not,
//   rehashing past initial capacity preserves identity, and all temporary GCHandles are freed on scope exit.
// - Empty string fields reuse the shared empty string singleton.
// - Empty T[] array fields always allocate a fresh T[0] (matching #274 / Unity), while List<T>._items
//   reuses the shared empty T[0] when reset to empty.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "assets/managed_fields.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "test_runner.h"

namespace {

using namespace radical;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

// ---- minimal fake IL2CPP runtime for managed_fields ----

struct FakeClass;
struct FakeType {
    int type_enum;
    FakeClass* klass;
};
struct FakeField {
    const char* name;
    const FakeType* type;
    size_t offset;
    int flags;
};
struct FakeClass {
    const char* ns = "";
    const char* name = "";
    FakeClass* parent = nullptr;
    FakeClass* elem = nullptr;
    int instance_size = 64;
    int array_elem_size = sizeof(void*);
    bool is_valuetype = false;
    bool is_enum = false;
    bool is_generic = false;
    std::vector<FakeField> fields{};
    FakeType type{};
};

struct FakeString {
    std::u16string chars;
};

struct FakeArray {
    FakeClass* elem = nullptr;
    uintptr_t length = 0;
    std::vector<uint8_t> data;
};

struct FakeObj {
    FakeClass* klass = nullptr;
    std::vector<uint8_t> storage;
};

std::vector<std::unique_ptr<FakeString>> g_strings;
std::vector<std::unique_ptr<FakeArray>> g_arrays;
std::vector<std::unique_ptr<FakeObj>> g_objs;
std::unordered_map<const void*, FakeClass*> g_obj_class;

int g_gchandle_allocs = 0;
int g_gchandle_frees = 0;
int g_array_allocs = 0;
int g_string_allocs = 0;
uintptr_t g_next_handle = 1;

FakeClass g_sys_object{"System", "Object", nullptr, nullptr, 16, sizeof(void*)};
FakeClass g_sys_string{"System", "String", &g_sys_object, nullptr, 24, sizeof(void*)};
FakeClass g_sys_int32{"System", "Int32", &g_sys_object, nullptr, 20, 4, true};
FakeClass g_int_arr{"System", "Int32[]", &g_sys_object, &g_sys_int32, 32, 4};
FakeClass g_list_int{"System.Collections.Generic", "List`1", &g_sys_object, nullptr, 40, sizeof(void*)};
FakeClass g_string_arr{"System", "String[]", &g_sys_object, &g_sys_string, 32, sizeof(void*)};
FakeClass g_holder{"Test", "Holder", &g_sys_object, nullptr, 128, sizeof(void*)};
FakeClass g_serialize_field{"UnityEngine", "SerializeField", &g_sys_object, nullptr, 16, sizeof(void*)};
FakeClass g_serialize_ref{"UnityEngine", "SerializeReference", &g_sys_object, nullptr, 16, sizeof(void*)};
FakeClass g_scriptable_obj{"UnityEngine", "ScriptableObject", &g_sys_object, nullptr, 16, sizeof(void*)};
FakeClass g_callback_recv{"UnityEngine", "ISerializationCallbackReceiver", nullptr, nullptr, 16, sizeof(void*)};

std::vector<FakeClass*> g_all_classes;

Il2CppClass* as_cls(FakeClass* c) { return reinterpret_cast<Il2CppClass*>(c); }
FakeClass* from_cls(Il2CppClass* c) { return reinterpret_cast<FakeClass*>(c); }
const Il2CppType* as_type(const FakeType* t) { return reinterpret_cast<const Il2CppType*>(t); }
const FakeType* from_type(const Il2CppType* t) { return reinterpret_cast<const FakeType*>(t); }

std::u16string decode_utf8(const char* s, uint32_t len) {
    std::u16string out;
    size_t i = 0;
    while (i < len) {
        unsigned char b0 = static_cast<unsigned char>(s[i]);
        uint32_t cp = 0xFFFD;
        if (b0 < 0x80) {
            cp = b0;
            i += 1;
        } else if ((b0 & 0xE0) == 0xC0 && i + 1 < len) {
            cp = ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
            i += 2;
        } else if ((b0 & 0xF0) == 0xE0 && i + 2 < len) {
            cp = ((b0 & 0x0Fu) << 12) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
            i += 3;
        } else if ((b0 & 0xF8) == 0xF0 && i + 3 < len) {
            cp = ((b0 & 0x07u) << 18) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                 ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) | (static_cast<unsigned char>(s[i + 3]) & 0x3Fu);
            i += 4;
        } else {
            i += 1;
        }
        if (cp <= 0xFFFF) {
            out.push_back(char16_t(cp));
        } else {
            cp -= 0x10000;
            out.push_back(char16_t(0xD800 | (cp >> 10)));
            out.push_back(char16_t(0xDC00 | (cp & 0x3FF)));
        }
    }
    return out;
}

int g_fake_domain = 1;
int g_fake_assembly = 1;
int g_fake_image = 1;

Il2CppDomain* f_domain_get() { return reinterpret_cast<Il2CppDomain*>(&g_fake_domain); }
const Il2CppAssembly** f_domain_get_assemblies(const Il2CppDomain*, size_t* size) {
    static const Il2CppAssembly* list[1] = {reinterpret_cast<const Il2CppAssembly*>(&g_fake_assembly)};
    *size = 1;
    return list;
}
const Il2CppImage* f_assembly_get_image(const Il2CppAssembly*) {
    return reinterpret_cast<const Il2CppImage*>(&g_fake_image);
}
const Il2CppImage* f_class_get_image(Il2CppClass*) { return reinterpret_cast<const Il2CppImage*>(&g_fake_image); }
const char* f_image_get_name(const Il2CppImage*) { return "Test.dll"; }
void f_gc_wbarrier_set_field(Il2CppObject*, void** target, void* value) { *target = value; }
Il2CppClass* f_class_from_name(const Il2CppImage*, const char* ns, const char* name) {
    for (FakeClass* c : g_all_classes) {
        if (std::strcmp(c->ns, ns ? ns : "") == 0 && std::strcmp(c->name, name ? name : "") == 0) return as_cls(c);
    }
    return nullptr;
}
Il2CppClass* f_class_from_type(const Il2CppType* t) { return t ? as_cls(from_type(t)->klass) : nullptr; }
const Il2CppType* f_class_get_type(Il2CppClass* k) { return k ? as_type(&from_cls(k)->type) : nullptr; }
int f_type_get_type(const Il2CppType* t) { return t ? from_type(t)->type_enum : 0; }
const char* f_class_get_name(Il2CppClass* k) { return k ? from_cls(k)->name : ""; }
const char* f_class_get_namespace(Il2CppClass* k) { return k ? from_cls(k)->ns : ""; }
Il2CppClass* f_class_get_parent(Il2CppClass* k) { return k ? as_cls(from_cls(k)->parent) : nullptr; }
Il2CppClass* f_class_get_declaring_type(Il2CppClass*) { return nullptr; }
int f_class_get_flags(const Il2CppClass*) { return 0; }
bool f_class_is_abstract(const Il2CppClass*) { return false; }
int32_t f_class_value_size(Il2CppClass* k, uint32_t* align) {
    if (align) *align = 4;
    return k ? from_cls(k)->array_elem_size : 0;
}
const Il2CppType* f_class_enum_basetype(Il2CppClass*) { return nullptr; }
Il2CppClass* f_class_get_element_class(Il2CppClass* k) { return k ? as_cls(from_cls(k)->elem) : nullptr; }
int32_t f_class_instance_size(Il2CppClass* k) { return k ? from_cls(k)->instance_size : 16; }
int32_t f_class_array_element_size(const Il2CppClass* k) {
    return k ? reinterpret_cast<const FakeClass*>(k)->array_elem_size : int32_t(sizeof(void*));
}
bool f_class_is_valuetype(const Il2CppClass* k) { return k && reinterpret_cast<const FakeClass*>(k)->is_valuetype; }
bool f_class_is_enum(const Il2CppClass* k) { return k && reinterpret_cast<const FakeClass*>(k)->is_enum; }
bool f_class_is_generic(const Il2CppClass* k) { return k && reinterpret_cast<const FakeClass*>(k)->is_generic; }
bool f_class_is_subclass_of(Il2CppClass* k, Il2CppClass* kc, bool) {
    for (FakeClass* c = from_cls(k); c; c = c->parent)
        if (c == from_cls(kc)) return true;
    return false;
}
FieldInfo* f_class_get_fields(Il2CppClass* k, void** iter) {
    auto* fc = from_cls(k);
    auto idx = reinterpret_cast<uintptr_t>(*iter);
    if (!fc || idx >= fc->fields.size()) return nullptr;
    *iter = reinterpret_cast<void*>(idx + 1);
    return reinterpret_cast<FieldInfo*>(&fc->fields[idx]);
}
FieldInfo* f_class_get_field_from_name(Il2CppClass* k, const char* name) {
    auto* fc = from_cls(k);
    if (!fc) return nullptr;
    for (auto& f : fc->fields)
        if (std::strcmp(f.name, name) == 0) return reinterpret_cast<FieldInfo*>(&f);
    return nullptr;
}
const char* f_field_get_name(FieldInfo* f) { return reinterpret_cast<FakeField*>(f)->name; }
const Il2CppType* f_field_get_type(FieldInfo* f) { return as_type(reinterpret_cast<FakeField*>(f)->type); }
size_t f_field_get_offset(FieldInfo* f) { return reinterpret_cast<FakeField*>(f)->offset; }
int f_field_get_flags(FieldInfo* f) { return reinterpret_cast<FakeField*>(f)->flags; }
bool f_field_has_attribute(FieldInfo*, Il2CppClass*) { return false; }
const MethodInfo* f_class_get_method_from_name(Il2CppClass*, const char*, int) { return nullptr; }
Il2CppObject* f_object_new(const Il2CppClass* k) {
    auto* fc = const_cast<FakeClass*>(reinterpret_cast<const FakeClass*>(k));
    auto o = std::make_unique<FakeObj>();
    o->klass = fc;
    o->storage.assign(size_t(fc->instance_size), 0);
    auto* ptr = reinterpret_cast<Il2CppObject*>(o->storage.data());
    g_obj_class[ptr] = o->klass;
    g_objs.push_back(std::move(o));
    return ptr;
}
Il2CppClass* f_object_get_class(Il2CppObject* o) {
    auto it = g_obj_class.find(o);
    return it == g_obj_class.end() ? nullptr : as_cls(it->second);
}
Il2CppString* f_string_new_len(const char* str, uint32_t length) {
    g_string_allocs++;
    auto s = std::make_unique<FakeString>();
    s->chars = decode_utf8(str ? str : "", length);
    auto* ptr = reinterpret_cast<Il2CppString*>(s.get());
    g_strings.push_back(std::move(s));
    return ptr;
}
int32_t f_string_length(Il2CppString* s) { return int32_t(reinterpret_cast<FakeString*>(s)->chars.size()); }
Il2CppChar* f_string_chars(Il2CppString* s) {
    auto& c = reinterpret_cast<FakeString*>(s)->chars;
    return reinterpret_cast<Il2CppChar*>(c.empty() ? nullptr : c.data());
}
Il2CppArray* f_array_new(Il2CppClass* elem, uintptr_t len) {
    g_array_allocs++;
    auto a = std::make_unique<FakeArray>();
    a->elem = from_cls(elem);
    a->length = len;
    a->data.assign(size_t(len) * size_t(a->elem->array_elem_size), 0);
    auto* ptr = reinterpret_cast<Il2CppArray*>(a.get());
    g_arrays.push_back(std::move(a));
    return ptr;
}
uint32_t f_array_length(Il2CppArray* a) { return a ? uint32_t(reinterpret_cast<FakeArray*>(a)->length) : 0; }
void* f_array_data_ptr(Il2CppArray* a) {
    if (!a) return nullptr;
    auto& d = reinterpret_cast<FakeArray*>(a)->data;
    return d.empty() ? nullptr : d.data();
}
Il2CppGCHandle f_gchandle_new(Il2CppObject*, bool) {
    g_gchandle_allocs++;
    return reinterpret_cast<Il2CppGCHandle>(g_next_handle++);
}
void f_gchandle_free(Il2CppGCHandle) { g_gchandle_frees++; }

void install_fake_runtime() {
    g_sys_object.type = {IL2CPP_TYPE_CLASS, &g_sys_object};
    g_sys_string.type = {IL2CPP_TYPE_STRING, &g_sys_string};
    g_sys_int32.type = {IL2CPP_TYPE_I4, &g_sys_int32};
    g_int_arr.type = {IL2CPP_TYPE_SZARRAY, &g_int_arr};
    g_string_arr.type = {IL2CPP_TYPE_SZARRAY, &g_string_arr};
    g_list_int.type = {IL2CPP_TYPE_GENERICINST, &g_list_int};
    g_list_int.fields = {
        {"_items", &g_int_arr.type, 16, 0x0001},
        {"_size", &g_sys_int32.type, 24, 0x0001},
    };
    g_holder.type = {IL2CPP_TYPE_CLASS, &g_holder};
    g_holder.fields = {
        {"s1", &g_sys_string.type, 16, 0x0006},
        {"s2", &g_sys_string.type, 24, 0x0006},
        {"arr1", &g_int_arr.type, 32, 0x0006},
        {"arr2", &g_int_arr.type, 40, 0x0006},
        {"list1", &g_list_int.type, 48, 0x0006},
        {"list2", &g_list_int.type, 56, 0x0006},
        {"strings", &g_string_arr.type, 64, 0x0006},
    };
    g_all_classes = {&g_sys_object, &g_sys_string, &g_sys_int32, &g_int_arr,      &g_string_arr,
                     &g_list_int,   &g_holder,     &g_serialize_field, &g_serialize_ref,
                     &g_scriptable_obj, &g_callback_recv};

    il2cpp::il2cpp_domain_get = f_domain_get;
    il2cpp::il2cpp_domain_get_assemblies = f_domain_get_assemblies;
    il2cpp::il2cpp_assembly_get_image = f_assembly_get_image;
    il2cpp::il2cpp_class_get_image = f_class_get_image;
    il2cpp::il2cpp_image_get_name = f_image_get_name;
    il2cpp::il2cpp_gc_wbarrier_set_field = f_gc_wbarrier_set_field;
    il2cpp::il2cpp_class_from_name = f_class_from_name;
    il2cpp::il2cpp_class_from_type = f_class_from_type;
    il2cpp::il2cpp_class_get_type = f_class_get_type;
    il2cpp::il2cpp_type_get_type = f_type_get_type;
    il2cpp::il2cpp_class_get_name = f_class_get_name;
    il2cpp::il2cpp_class_get_namespace = f_class_get_namespace;
    il2cpp::il2cpp_class_get_parent = f_class_get_parent;
    il2cpp::il2cpp_class_get_declaring_type = f_class_get_declaring_type;
    il2cpp::il2cpp_class_get_flags = f_class_get_flags;
    il2cpp::il2cpp_class_is_abstract = f_class_is_abstract;
    il2cpp::il2cpp_class_value_size = f_class_value_size;
    il2cpp::il2cpp_class_enum_basetype = f_class_enum_basetype;
    il2cpp::il2cpp_class_get_element_class = f_class_get_element_class;
    il2cpp::il2cpp_class_instance_size = f_class_instance_size;
    il2cpp::il2cpp_class_array_element_size = f_class_array_element_size;
    il2cpp::il2cpp_class_is_valuetype = f_class_is_valuetype;
    il2cpp::il2cpp_class_is_enum = f_class_is_enum;
    il2cpp::il2cpp_class_is_generic = f_class_is_generic;
    il2cpp::il2cpp_class_is_subclass_of = f_class_is_subclass_of;
    il2cpp::il2cpp_class_get_fields = f_class_get_fields;
    il2cpp::il2cpp_class_get_field_from_name = f_class_get_field_from_name;
    il2cpp::il2cpp_field_get_name = f_field_get_name;
    il2cpp::il2cpp_field_get_type = f_field_get_type;
    il2cpp::il2cpp_field_get_offset = f_field_get_offset;
    il2cpp::il2cpp_field_get_flags = f_field_get_flags;
    il2cpp::il2cpp_field_has_attribute = f_field_has_attribute;
    il2cpp::il2cpp_class_get_method_from_name = f_class_get_method_from_name;
    il2cpp::il2cpp_object_new = f_object_new;
    il2cpp::il2cpp_object_get_class = f_object_get_class;
    il2cpp::il2cpp_string_new_len = f_string_new_len;
    il2cpp::il2cpp_string_length = f_string_length;
    il2cpp::il2cpp_string_chars = f_string_chars;
    il2cpp::il2cpp_array_new = f_array_new;
    il2cpp::il2cpp_array_length = f_array_length;
    il2cpp::il2cpp_array_data_ptr = f_array_data_ptr;
    il2cpp::il2cpp_gchandle_new = f_gchandle_new;
    il2cpp::il2cpp_gchandle_free = f_gchandle_free;
}

void write_i32(std::vector<uint8_t>& out, int32_t v) {
    uint8_t b[4];
    std::memcpy(b, &v, 4);
    out.insert(out.end(), b, b + 4);
}

void write_aligned_string(std::vector<uint8_t>& out, const std::string& s) {
    write_i32(out, int32_t(s.size()));
    out.insert(out.end(), s.begin(), s.end());
    while (out.size() % 4 != 0) out.push_back(0);
}

std::vector<uint8_t> make_holder_blob(const std::string& s1, const std::string& s2,
                                      const std::vector<std::string>& strings) {
    std::vector<uint8_t> b;
    write_aligned_string(b, s1);
    write_aligned_string(b, s2);
    write_i32(b, 0);  // arr1: empty int[]
    write_i32(b, 0);  // arr2: empty int[]
    write_i32(b, 0);  // list1: empty List<int>
    write_i32(b, 0);  // list2: empty List<int>
    write_i32(b, int32_t(strings.size()));
    for (const std::string& s : strings) write_aligned_string(b, s);
    return b;
}

}  // namespace

RADICAL_TEST_MAIN() {
    // 1. Direct utf8_equals_utf16 checks.
    {
        const uint16_t ascii[] = {'h', 'e', 'l', 'l', 'o'};
        expect(assets::utf8_equals_utf16("hello", 5, ascii, 5), "utf8_equals_utf16: ASCII match");
        expect(!assets::utf8_equals_utf16("hell", 4, ascii, 5), "utf8_equals_utf16: shorter UTF-8 mismatch");
        expect(!assets::utf8_equals_utf16("hello!", 6, ascii, 5), "utf8_equals_utf16: longer UTF-8 mismatch");

        const uint16_t nul[] = {'a', 0, 'b'};
        expect(assets::utf8_equals_utf16("a\0b", 3, nul, 3), "utf8_equals_utf16: embedded NUL match");

        // 2-byte U+00E9 ('é'), 3-byte U+6F22 ('漢'), 4-byte U+1F600 ('😀' -> D83D DE00).
        const char utf8_multi[] = "\xC3\xA9\xE6\xBC\xA2\xF0\x9F\x98\x80";
        const uint16_t u16_multi[] = {0x00E9, 0x6F22, 0xD83D, 0xDE00};
        expect(assets::utf8_equals_utf16(utf8_multi, sizeof(utf8_multi) - 1, u16_multi, 4),
               "utf8_equals_utf16: 2/3/4-byte UTF-8 and surrogate pair match");

        // Overlong encoding of '/' (C0 AF) and UTF-8-encoded surrogate (ED A0 80) must be rejected.
        const uint16_t slash[] = {'/'};
        expect(!assets::utf8_equals_utf16("\xC0\xAF", 2, slash, 1), "utf8_equals_utf16: rejects overlong 2-byte");
        const uint16_t surr[] = {0xD800};
        expect(!assets::utf8_equals_utf16("\xED\xA0\x80", 3, surr, 1), "utf8_equals_utf16: rejects UTF-8 surrogate");
        expect(!assets::utf8_equals_utf16("\xE6\xBC", 2, u16_multi + 1, 1),
               "utf8_equals_utf16: rejects truncated 3-byte sequence");
    }

    install_fake_runtime();

    // 2. Standalone read of a >= 512-byte blob: no per-blob string pool, GCHandle, or string[] chunk churn.
    {
        std::string big(600, 'x');
        auto blob = make_holder_blob("", big, {});
        expect(blob.size() >= 512, "standalone test blob is >= 512 bytes");

        // Warm init_globals() + empty_array_of<int>() once before counting steady-state allocations.
        Il2CppObject* warm = f_object_new(as_cls(&g_holder));
        auto warm_res = assets::read_managed_fields(warm, as_cls(&g_holder), blob.data(), blob.size(), nullptr, "warm",
                                                    false);
        expect(warm_res.complete, "warm standalone read completes");

        const int handles_before = g_gchandle_allocs;
        const int arrays_before = g_array_allocs;
        Il2CppObject* obj = f_object_new(as_cls(&g_holder));
        auto res = assets::read_managed_fields(obj, as_cls(&g_holder), blob.data(), blob.size(), nullptr, "standalone",
                                               false);
        expect(res.complete, "standalone read completes");
        expect(g_gchandle_allocs == handles_before, "standalone >= 512B read creates zero GCHandles");
        // Expect exactly 3 arrays: arr1 (fresh T[0]), arr2 (fresh T[0]), strings (fresh string[0]).
        // list1 and list2 reuse cached empty_array_of<int>() (0 allocs), and no string[] pool chunk is created.
        expect(g_array_allocs - arrays_before == 3,
               "standalone read allocates only fresh array fields (no pool chunk, List<T>._items shared)");

        auto* base = reinterpret_cast<uint8_t*>(obj);
        auto* arr1 = *reinterpret_cast<Il2CppArray**>(base + 32);
        auto* arr2 = *reinterpret_cast<Il2CppArray**>(base + 40);
        expect(arr1 && arr2 && arr1 != arr2, "empty T[] array fields get distinct fresh T[0] instances (#274)");

        auto* list1 = *reinterpret_cast<Il2CppObject**>(base + 48);
        auto* list2 = *reinterpret_cast<Il2CppObject**>(base + 56);
        auto* items1 = *reinterpret_cast<Il2CppArray**>(reinterpret_cast<uint8_t*>(list1) + 16);
        auto* items2 = *reinterpret_cast<Il2CppArray**>(reinterpret_cast<uint8_t*>(list2) + 16);
        expect(items1 && items1 == items2, "empty List<T>._items reuses shared 0-length T[] singleton");

        auto* s1_warm = *reinterpret_cast<Il2CppString**>(reinterpret_cast<uint8_t*>(warm) + 16);
        auto* s1_obj = *reinterpret_cast<Il2CppString**>(base + 16);
        expect(s1_warm && s1_warm == s1_obj, "empty strings reuse shared String.Empty singleton");
    }

    // 3. StringPoolScope deduplicates repeated ASCII/UTF-8 strings, handles rehash + nested scopes, and frees handles.
    {
        std::vector<std::string> many;
        many.reserve(400);
        for (int i = 0; i < 320; i++) many.push_back("unique_key_" + std::to_string(i));
        many.push_back("\xC3\xA9\xE6\xBC\xA2\xF0\x9F\x98\x80");
        many.push_back("\xC3\xA9\xE6\xBC\xA2\xF0\x9F\x98\x80");
        many.push_back("unique_key_42");
        many.push_back("unique_key_319");
        auto blob = make_holder_blob("shared_tag", "shared_tag", many);

        const int handles_before = g_gchandle_allocs;
        const int frees_before = g_gchandle_frees;
        {
            assets::StringPoolScope outer;
            assets::StringPoolScope inner;  // nested scope reuses outer
            Il2CppObject* obj = f_object_new(as_cls(&g_holder));
            auto res = assets::read_managed_fields(obj, as_cls(&g_holder), blob.data(), blob.size(), nullptr, "pooled",
                                                   false);
            expect(res.complete, "pooled read completes");

            auto* base = reinterpret_cast<uint8_t*>(obj);
            auto* s1 = *reinterpret_cast<Il2CppString**>(base + 16);
            auto* s2 = *reinterpret_cast<Il2CppString**>(base + 24);
            expect(s1 && s1 == s2, "StringPoolScope deduplicates repeated ASCII strings");

            auto* str_arr = *reinterpret_cast<Il2CppArray**>(base + 64);
            auto** elems = static_cast<Il2CppString**>(managed::array_data(str_arr));
            expect(elems[320] && elems[320] == elems[321],
                   "StringPoolScope deduplicates multi-byte UTF-8 and emoji surrogate strings");
            expect(elems[42] == elems[322] && elems[319] == elems[323],
                   "StringPoolScope preserves identity across open-addressed table rehash");
            expect(elems[0] != elems[1], "StringPoolScope keeps distinct strings distinct");
        }
        const int created_handles = g_gchandle_allocs - handles_before;
        const int freed_handles = g_gchandle_frees - frees_before;
        expect(created_handles >= 2 && created_handles == freed_handles,
               "StringPoolScope frees every chunk GCHandle on exit");
    }

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
