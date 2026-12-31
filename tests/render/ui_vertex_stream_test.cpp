// CanvasRenderer's UIVertex streams (bindings/ui.cpp), which uGUI's VertexHelper uses for every mesh effect (Shadow,
// Outline): SplitUIVertexStreams turns a triangle list of UIVertex into one list per channel plus identity indices,
// CreateUIVertexStream turns the channels back into one UIVertex per index. Over a minimal fake IL2CPP table with
// managed List<T> objects (_items, _size, _version). Headless.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "text/layout.h"
#include "test_runner.h"

using namespace radical;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

struct FakeClass;
struct FakeType {
    FakeClass* klass = nullptr;
};
struct FakeField {
    const char* name;
    size_t offset;
    FakeType* type;
};
struct FakeClass {
    int elem_size = 0;             // an element class: its size in an array
    FakeClass* elem = nullptr;     // an array class: its element
    std::vector<FakeField> fields; // a List<T> class
    FakeType type;
};

// List<T>: 16-byte header, then _items, _size, _version.
struct FakeList {
    uint8_t header[16];
    Il2CppArray* items;
    int32_t size;
    int32_t version;
};
// T[]: 16-byte header, length, then the data from offset 32.
struct FakeArray {
    uint8_t header[16];
    uint32_t length;
    uint8_t pad[12];
};

std::unordered_map<const void*, FakeClass*> g_class_of;

FakeClass make_elem(int size) {
    FakeClass c;
    c.elem_size = size;
    return c;
}

FakeClass g_uivertex = make_elem(sizeof(text::UIVertex)), g_v3 = make_elem(12), g_v4 = make_elem(16),
          g_c32 = make_elem(4), g_i32 = make_elem(4);
FakeClass g_arr_uivertex, g_arr_v3, g_arr_v4, g_arr_c32, g_arr_i32;
FakeClass g_list_uivertex, g_list_v3, g_list_v4, g_list_c32, g_list_i32;

void make_list_class(FakeClass& list, FakeClass& arr, FakeClass& elem) {
    arr.elem = &elem;
    arr.type.klass = &arr;
    list.fields = {{"_items", offsetof(FakeList, items), &arr.type},
                   {"_size", offsetof(FakeList, size), nullptr},
                   {"_version", offsetof(FakeList, version), nullptr}};
}

Il2CppArray* new_array(FakeClass* elem, uintptr_t n) {
    auto* a = static_cast<FakeArray*>(std::calloc(1, sizeof(FakeArray) + n * size_t(elem->elem_size)));
    a->length = uint32_t(n);
    return reinterpret_cast<Il2CppArray*>(a);
}

Il2CppObject* new_list(FakeClass& cls) {
    auto* l = static_cast<FakeList*>(std::calloc(1, sizeof(FakeList)));
    g_class_of[l] = &cls;
    return reinterpret_cast<Il2CppObject*>(l);
}

// The list's elements as T values (an element of a Vector3 list is three floats).
template <class T>
std::vector<T> contents(Il2CppObject* list) {
    auto* l = reinterpret_cast<FakeList*>(list);
    const FakeClass* elem = g_class_of[list]->fields[0].type->klass->elem;
    std::vector<T> out(size_t(l->size) * size_t(elem->elem_size) / sizeof(T));
    if (!out.empty()) std::memcpy(out.data(), reinterpret_cast<uint8_t*>(l->items) + sizeof(FakeArray), out.size() * sizeof(T));
    return out;
}

// Replaces the list's elements with `v` read as raw elements of `elem` (three floats make one Vector3).
template <class T>
void set_contents(Il2CppObject* list, FakeClass& elem, const std::vector<T>& v) {
    auto* l = reinterpret_cast<FakeList*>(list);
    const size_t n = v.size() * sizeof(T) / size_t(elem.elem_size);
    l->items = new_array(&elem, n);
    if (n) std::memcpy(reinterpret_cast<uint8_t*>(l->items) + sizeof(FakeArray), v.data(), n * size_t(elem.elem_size));
    l->size = int32_t(n);
}

void install_fakes() {
    make_list_class(g_list_uivertex, g_arr_uivertex, g_uivertex);
    make_list_class(g_list_v3, g_arr_v3, g_v3);
    make_list_class(g_list_v4, g_arr_v4, g_v4);
    make_list_class(g_list_c32, g_arr_c32, g_c32);
    make_list_class(g_list_i32, g_arr_i32, g_i32);
    il2cpp::il2cpp_object_get_class = [](Il2CppObject* o) -> Il2CppClass* {
        auto it = g_class_of.find(o);
        return it == g_class_of.end() ? nullptr : reinterpret_cast<Il2CppClass*>(it->second);
    };
    il2cpp::il2cpp_class_get_field_from_name = [](Il2CppClass* k, const char* name) -> FieldInfo* {
        for (FakeField& f : reinterpret_cast<FakeClass*>(k)->fields)
            if (std::strcmp(f.name, name) == 0) return reinterpret_cast<FieldInfo*>(&f);
        return nullptr;
    };
    il2cpp::il2cpp_field_get_offset = [](FieldInfo* f) -> size_t { return reinterpret_cast<FakeField*>(f)->offset; };
    il2cpp::il2cpp_field_get_type = [](FieldInfo* f) -> const Il2CppType* {
        return reinterpret_cast<const Il2CppType*>(reinterpret_cast<FakeField*>(f)->type);
    };
    il2cpp::il2cpp_class_from_type = [](const Il2CppType* t) -> Il2CppClass* {
        return t ? reinterpret_cast<Il2CppClass*>(reinterpret_cast<const FakeType*>(t)->klass) : nullptr;
    };
    il2cpp::il2cpp_class_get_element_class = [](Il2CppClass* k) -> Il2CppClass* {
        return reinterpret_cast<Il2CppClass*>(reinterpret_cast<FakeClass*>(k)->elem);
    };
    il2cpp::il2cpp_class_array_element_size = [](const Il2CppClass* k) -> int {
        return reinterpret_cast<const FakeClass*>(k)->elem_size;
    };
    il2cpp::il2cpp_array_new = [](Il2CppClass* elem, uintptr_t n) -> Il2CppArray* {
        return new_array(reinterpret_cast<FakeClass*>(elem), n);
    };
    il2cpp::il2cpp_array_length = [](Il2CppArray* a) -> uint32_t { return reinterpret_cast<FakeArray*>(a)->length; };
    il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* a) -> void* { return reinterpret_cast<uint8_t*>(a) + sizeof(FakeArray); };
    il2cpp::il2cpp_gc_wbarrier_set_field = [](Il2CppObject*, void** slot, void* value) { *slot = value; };
}

text::UIVertex vertex(float k) {
    text::UIVertex v{};
    v.position[0] = k, v.position[1] = k + 0.5f, v.position[2] = 0;
    v.normal[2] = -1;
    v.tangent[0] = 1, v.tangent[3] = -1;
    v.color[0] = uint8_t(k), v.color[3] = 200;
    v.uv0[0] = k / 10, v.uv0[1] = k / 20;
    v.uv1[0] = k * 2;
    v.uv2[1] = k * 3;
    v.uv3[2] = k * 4;
    return v;
}

bool same(const text::UIVertex& a, const text::UIVertex& b) { return std::memcmp(&a, &b, sizeof a) == 0; }

}  // namespace

RADICAL_TEST_MAIN() {
    install_fakes();
    using Split = void (*)(Il2CppObject*, Il2CppObject*, Il2CppObject*, Il2CppObject*, Il2CppObject*, Il2CppObject*,
                           Il2CppObject*, Il2CppObject*, Il2CppObject*);
    using SplitIdx = void (*)(Il2CppObject*, Il2CppObject*);
    using Create = void (*)(Il2CppObject*, Il2CppObject*, Il2CppObject*, Il2CppObject*, Il2CppObject*, Il2CppObject*,
                            Il2CppObject*, Il2CppObject*, Il2CppObject*, Il2CppObject*);
    auto split = reinterpret_cast<Split>(icalls::registered_for_test(
        "UnityEngine.CanvasRenderer::SplitUIVertexStreamsInternal(System.Object,System.Object,System.Object,"
        "System.Object,System.Object,System.Object,System.Object,System.Object,System.Object)"));
    auto split_idx = reinterpret_cast<SplitIdx>(
        icalls::registered_for_test("UnityEngine.CanvasRenderer::SplitIndicesStreamsInternal(System.Object,System.Object)"));
    auto create = reinterpret_cast<Create>(icalls::registered_for_test(
        "UnityEngine.CanvasRenderer::CreateUIVertexStreamInternal(System.Object,System.Object,System.Object,"
        "System.Object,System.Object,System.Object,System.Object,System.Object,System.Object,System.Object)"));
    expect(split && split_idx && create, "the three CanvasRenderer stream icalls are implemented");
    if (!split || !split_idx || !create) return 1;

    const std::vector<text::UIVertex> tri = {vertex(1), vertex(2), vertex(3), vertex(3), vertex(4), vertex(1)};
    Il2CppObject* verts = new_list(g_list_uivertex);
    set_contents(verts, g_uivertex, tri);
    Il2CppObject* pos = new_list(g_list_v3);
    Il2CppObject* col = new_list(g_list_c32);
    Il2CppObject* uv0 = new_list(g_list_v4);
    Il2CppObject* uv1 = new_list(g_list_v4);
    Il2CppObject* uv2 = new_list(g_list_v4);
    Il2CppObject* uv3 = new_list(g_list_v4);
    Il2CppObject* nor = new_list(g_list_v3);
    Il2CppObject* tan = new_list(g_list_v4);
    Il2CppObject* idx = new_list(g_list_i32);
    set_contents(pos, g_v3, std::vector<float>(3 * 9, 7.0f));  // old contents: replaced, not appended to

    split(verts, pos, col, uv0, uv1, uv2, uv3, nor, tan);
    split_idx(verts, idx);
    const auto p = contents<float>(pos);
    expect(p.size() == 3 * tri.size(), "SplitUIVertexStreams: positions replaced, one per vertex");
    expect(p.size() >= 6 && p[3] == 2 && p[4] == 2.5f, "  each vertex's position");
    const auto c = contents<uint32_t>(col);
    expect(c.size() == tri.size() && std::memcmp(&c[4], tri[4].color, 4) == 0, "  colours");
    const auto u3 = contents<float>(uv3);
    expect(u3.size() == 4 * tri.size() && u3[4 * 2 + 2] == 12, "  uv3");
    const auto t = contents<float>(tan);
    expect(t.size() == 4 * tri.size() && t[3] == -1, "  tangents");
    const auto i = contents<int32_t>(idx);
    expect(i == std::vector<int32_t>({0, 1, 2, 3, 4, 5}), "SplitIndicesStreams: one index per vertex, in order");
    expect(reinterpret_cast<FakeList*>(idx)->version == 1, "  the list's version moves (enumerators see the change)");

    // Back to a triangle list: what Shadow's ModifyMesh reads, unchanged by the round trip.
    Il2CppObject* back = new_list(g_list_uivertex);
    create(back, pos, col, uv0, uv1, uv2, uv3, nor, tan, idx);
    const auto b = contents<text::UIVertex>(back);
    bool all = b.size() == tri.size();
    for (size_t k = 0; all && k < b.size(); k++) all = same(b[k], tri[k]);
    expect(all, "CreateUIVertexStream(SplitUIVertexStreams(v)) == v");

    // One vertex per index, shared vertices repeated (a quad's two triangles), missing channels zero.
    set_contents(idx, g_i32, std::vector<int32_t>({0, 1, 2, 2, 3, 0}));
    set_contents(uv1, g_v4, std::vector<float>{});
    create(back, pos, col, uv0, uv1, uv2, uv3, nor, tan, idx);
    const auto q = contents<text::UIVertex>(back);
    text::UIVertex want = tri[3];
    std::memset(want.uv1, 0, sizeof want.uv1);
    expect(q.size() == 6 && same(q[4], want), "CreateUIVertexStream: one vertex per index; an empty channel reads 0");

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
