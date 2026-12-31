// Direct Unity 2020 icalls use managed wrappers. The fake runtime keeps m_CachedPtr at offset zero.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "render/formats.h"
#include "render/renderer.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "test_runner.h"

using namespace radical;
using namespace radical::render;

namespace {
int failures;
void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) failures++;
}

template <class F>
F icall(const char* name) {
    void* fn = icalls::registered_for_test(name);
    if (!fn) {
        std::printf("FAIL missing %s\n", name);
        std::exit(1);
    }
    return reinterpret_cast<F>(fn);
}

using Obj = Il2CppObject*;
Obj wrapper(Object* native = nullptr) {
    Obj o = static_cast<Obj>(std::calloc(1, sizeof(intptr_t)));
    if (native) managed::bind_wrapper(native, o);
    return o;
}

using Text = std::vector<Il2CppChar>;
Il2CppString* text(Text& value) { return reinterpret_cast<Il2CppString*>(&value); }

struct FakeClass {
    size_t elem_size;
};

struct FakeArray {
    void* data;
    uint32_t length;
    Il2CppArray* managed() { return reinterpret_cast<Il2CppArray*>(this); }
};

FakeClass g_cls_single{sizeof(float)};
FakeClass g_cls_vec4{sizeof(Vector4)};
FakeClass g_cls_color{sizeof(Color)};
Il2CppAssembly* g_fake_asm_ptr = reinterpret_cast<Il2CppAssembly*>(1);
}  // namespace

RADICAL_TEST_MAIN() {
    il2cpp::il2cpp_object_get_class = [](Obj) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_gc_alloc_fixed = [](size_t n) { return std::calloc(1, n); };
    il2cpp::il2cpp_gc_wbarrier_set_field = [](Obj, void** p, void* v) { *p = v; };
    il2cpp::il2cpp_string_chars = [](Il2CppString* s) { return reinterpret_cast<Text*>(s)->data(); };
    il2cpp::il2cpp_string_length = [](Il2CppString* s) { return int32_t(reinterpret_cast<Text*>(s)->size()); };
    il2cpp::il2cpp_string_new_len = [](const char* s, uint32_t n) {
        static Text result;
        result.assign(s, s + n);
        return text(result);
    };
    il2cpp::il2cpp_domain_get = []() -> Il2CppDomain* { return reinterpret_cast<Il2CppDomain*>(1); };
    il2cpp::il2cpp_domain_get_assemblies = [](const Il2CppDomain*, size_t* size) -> const Il2CppAssembly** {
        *size = 1;
        return const_cast<const Il2CppAssembly**>(&g_fake_asm_ptr);
    };
    il2cpp::il2cpp_assembly_get_image = [](const Il2CppAssembly*) -> const Il2CppImage* {
        return reinterpret_cast<const Il2CppImage*>(1);
    };
    il2cpp::il2cpp_image_get_name = [](const Il2CppImage*) -> const char* { return "UnityEngine.CoreModule.dll"; };
    il2cpp::il2cpp_class_from_name = [](const Il2CppImage*, const char* ns, const char* name) -> Il2CppClass* {
        if (std::strcmp(ns, "System") == 0 && std::strcmp(name, "Single") == 0)
            return reinterpret_cast<Il2CppClass*>(&g_cls_single);
        if (std::strcmp(ns, "UnityEngine") == 0 && std::strcmp(name, "Vector4") == 0)
            return reinterpret_cast<Il2CppClass*>(&g_cls_vec4);
        if (std::strcmp(ns, "UnityEngine") == 0 && std::strcmp(name, "Color") == 0)
            return reinterpret_cast<Il2CppClass*>(&g_cls_color);
        return nullptr;
    };
    il2cpp::il2cpp_array_new = [](Il2CppClass* cls, uintptr_t len) -> Il2CppArray* {
        auto* fc = reinterpret_cast<FakeClass*>(cls);
        auto* a = new FakeArray{len ? std::calloc(len, fc ? fc->elem_size : sizeof(void*)) : nullptr, uint32_t(len)};
        return a->managed();
    };
    il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* a) { return reinterpret_cast<FakeArray*>(a)->data; };
    il2cpp::il2cpp_array_length = [](Il2CppArray* a) { return reinterpret_cast<FakeArray*>(a)->length; };

    Text gain{'_', 'G', 'a', 'i', 'n'}, tex{'_', 'T', 'e', 'x'}, unicode{'_', 0x3b1};
    auto id = icall<int32_t (*)(Il2CppString*)>("UnityEngine.Shader::PropertyToID(System.String)");
    int32_t g = id(text(gain)), t = id(text(tex));
    expect(g != 0 && g != t && g == property_id("_Gain") && t == property_id("_Tex") &&
               id(text(unicode)) == property_id("_\xce\xb1"),
           "managed strings use the renderer's property IDs");

    auto* shader = new Shader();
    shader->name = "Hidden/BlitCopy";
    shader->data = std::make_shared<ShaderData>();
    Obj s = wrapper(shader);
    Text shader_name(shader->name.c_str(), shader->name.c_str() + shader->name.size());
    auto find = icall<Obj (*)(Il2CppString*)>("UnityEngine.ResourcesAPIInternal::FindShaderByName(System.String)");
    auto legacy = icall<Obj (*)(Il2CppString*)>("UnityEngine.Shader::Find(System.String)");
    expect(legacy(text(shader_name)) == s, "Shader.Find returns the bound shader wrapper");
    auto builtin = icall<Obj (*)(Il2CppString*)>("UnityEngine.Shader::FindBuiltin(System.String)");
    expect(find(text(shader_name)) == s && builtin(text(shader_name)) == s, "both lookups return the bound shader");
    auto enabled = icall<bool (*)(Il2CppString*)>("UnityEngine.Shader::IsKeywordEnabled(System.String)");
    icall<void (*)(Il2CppString*)>("UnityEngine.Shader::EnableKeyword(System.String)")(text(gain));
    expect(enabled(text(gain)), "enable global shader keyword");
    icall<void (*)(Il2CppString*)>("UnityEngine.Shader::DisableKeyword(System.String)")(text(gain));
    expect(!enabled(text(gain)), "disable global shader keyword");
    auto supported = icall<bool (*)(Obj)>("UnityEngine.Shader::get_isSupported()");
    expect(!supported(s) && !supported(nullptr), "missing stages are unsupported");
    auto& pass = shader->data->subshaders.emplace_back().passes.emplace_back();
    pass.vs.variants.emplace_back();
    pass.ps.variants.emplace_back();
    expect(supported(s), "a pass with both stages is supported");
    auto& prop = shader->data->properties.emplace_back();
    prop.name = "_Gain";
    prop.prop = g;
    prop.type = 2;
    prop.flags = 1;
    prop.def[0] = 0.25f;
    shader->data->build_property_index();
    auto index = icall<int32_t (*)(Obj, Il2CppString*)>("UnityEngine.Shader::FindPropertyIndex(System.String)");
    auto name = icall<Il2CppString* (*)(Obj, int32_t)>("UnityEngine.Shader::GetPropertyName(UnityEngine.Shader,System.Int32)");
    auto name_id = icall<int32_t (*)(Obj, int32_t)>("UnityEngine.Shader::GetPropertyNameId(UnityEngine.Shader,System.Int32)");
    auto count = icall<int32_t (*)(Obj)>("UnityEngine.Shader::GetPropertyCount()");
    expect(count(s) == 1 && index(s, text(gain)) == 0 && index(s, text(tex)) == -1 && name_id(s, 0) == g &&
               id(name(s, 0)) == g && name_id(s, -1) == -1 && !name(s, 1),
           "shader property names, indices and IDs agree");

    Obj m = wrapper(), src = wrapper(new Texture2D());
    icall<void (*)(Obj, Obj)>("UnityEngine.Material::CreateWithShader(UnityEngine.Material,UnityEngine.Shader)")(m, s);
    auto get_shader = icall<Obj (*)(Obj)>("UnityEngine.Material::get_shader()");
    auto get_float = icall<float (*)(Obj, int32_t)>("UnityEngine.Material::GetFloatImpl(System.Int32)");
    auto get_tex = icall<Obj (*)(Obj, int32_t)>("UnityEngine.Material::GetTextureImpl(System.Int32)");
    auto set_global = icall<void (*)(int32_t, Obj)>("UnityEngine.Shader::SetGlobalTextureImpl(System.Int32,UnityEngine.Texture)");
    auto get_global = icall<Obj (*)(int32_t)>("UnityEngine.Shader::GetGlobalTextureImpl(System.Int32)");
    expect(get_shader(m) == s && get_float(m, g) == 0.25f, "constructor binds the wrapper and applies defaults");
    auto has = icall<bool (*)(Obj, int32_t)>("UnityEngine.Material::HasProperty(System.Int32)");
    auto first = icall<int32_t (*)(Obj, int32_t)>(
        "UnityEngine.Material::GetFirstPropertyNameIdByAttribute(UnityEngine.Rendering.ShaderPropertyFlags)");
    expect(has(m, g) && !has(m, t) && first(m, 1) == g && first(m, 2) == -1, "material consults the shader's properties");
    icall<void (*)(Obj, int32_t, float)>("UnityEngine.Material::SetFloatImpl(System.Int32,System.Single)")(m, g, 2.5f);
    icall<void (*)(Obj, int32_t, Obj)>("UnityEngine.Material::SetTextureImpl(System.Int32,UnityEngine.Texture)")(m, t, src);
    set_global(t, src);
    expect(get_global(t) == src && get_tex(m, t) == src && get_float(m, g) == 2.5f, "wrapper identity and float value");
    set_global(t, nullptr);
    expect(!get_global(t) && get_tex(m, t) == src, "clearing a global leaves the material alone");
    auto set_color = icall<void (*)(Obj, int32_t, const Color*)>(
        "UnityEngine.Material::SetColorImpl_Injected(System.Int32,UnityEngine.Color&)");
    auto get_color = icall<void (*)(Obj, int32_t, Color*)>(
        "UnityEngine.Material::GetColorImpl_Injected(System.Int32,UnityEngine.Color&)");
    auto read_native = icall<void (*)(intptr_t, int32_t, Color*)>(
        "UnityEngine.Material::GetColorImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Color&)");
    const int32_t tint = property_id("_Tint");
    Color input{1.5f, -0.25f, 0.75f, 0.125f}, direct{}, native{};
    set_color(m, tint, &input);
    get_color(m, tint, &direct);
    read_native(managed::cached_ptr(m), tint, &native);
    auto matches = [&](Color c) { return c.r == input.r && c.g == input.g && c.b == input.b && c.a == input.a; };
    expect(matches(direct) && matches(native), "the managed receiver and native pointer share all four color channels");

    auto set_matrix = icall<void (*)(Obj, int32_t, const Matrix4*)>(
        "UnityEngine.Material::SetMatrixImpl_Injected(System.Int32,UnityEngine.Matrix4x4&)");
    auto get_matrix = icall<void (*)(Obj, int32_t, Matrix4*)>(
        "UnityEngine.Material::GetMatrixImpl_Injected(System.Int32,UnityEngine.Matrix4x4&)");
    auto read_matrix = icall<void (*)(intptr_t, int32_t, Matrix4*)>(
        "UnityEngine.Material::GetMatrixImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Matrix4x4&)");
    const int32_t basis = property_id("_Basis");
    const Matrix4 matrix{{1, -2, 3, 4, 5, 6, -7, 8, 9, 10, 11, -12, 13, 14, 15, 0.5f}};
    Matrix4 from_wrapper{}, from_native{};
    set_matrix(m, basis, &matrix);
    get_matrix(m, basis, &from_wrapper);
    read_matrix(managed::cached_ptr(m), basis, &from_native);
    expect(std::equal(matrix.m, matrix.m + 16, from_wrapper.m) && std::equal(matrix.m, matrix.m + 16, from_native.m),
           "direct and native material reads preserve all 16 matrix elements in column order");

    Obj copy = wrapper();
    icall<void (*)(Obj, Obj)>("UnityEngine.Material::CreateWithMaterial(UnityEngine.Material,UnityEngine.Material)")(copy, m);
    expect(get_shader(copy) == s && get_tex(copy, t) == src && get_float(copy, g) == 2.5f, "copy constructor keeps values");

    // True 32-bit Integer precision, _ST sync, and CopyPropertiesFromMaterial (renderQueue + shader-declared props).
    {
        auto set_int = icall<void (*)(intptr_t, int32_t, int32_t)>(
            "UnityEngine.Material::SetIntImpl_Injected(System.IntPtr,System.Int32,System.Int32)");
        auto get_int = icall<int32_t (*)(intptr_t, int32_t)>(
            "UnityEngine.Material::GetIntImpl_Injected(System.IntPtr,System.Int32)");
        auto set_st_scl = icall<void (*)(intptr_t, int32_t, const Vector2*)>(
            "UnityEngine.Material::SetTextureScaleImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Vector2&)");
        auto get_st = icall<void (*)(intptr_t, int32_t, Vector4*)>(
            "UnityEngine.Material::GetTextureScaleAndOffsetImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Vector4&)");
        auto set_vec = icall<void (*)(intptr_t, int32_t, const Color*)>(
            "UnityEngine.Material::SetColorImpl_Injected(System.IntPtr,System.Int32,UnityEngine.Color&)");
        auto set_q = icall<void (*)(intptr_t, int32_t)>("UnityEngine.Material::set_renderQueue_Injected(System.IntPtr,System.Int32)");
        auto get_q = icall<int32_t (*)(intptr_t)>("UnityEngine.Material::get_renderQueue_Injected(System.IntPtr)");
        auto copy_props = icall<void (*)(intptr_t, intptr_t)>(
            "UnityEngine.Material::CopyPropertiesFromMaterial_Injected(System.IntPtr,System.IntPtr)");
        const intptr_t mp = managed::cached_ptr(m);
        const int32_t big_id = property_id("_BigInt");
        set_int(mp, big_id, 16777217);
        expect(get_int(mp, big_id) == 16777217, "Material SetInt/GetInt preserves exact 32-bit int > 2^24");
        const Vector2 scl{2.0f, 3.0f};
        set_st_scl(mp, t, &scl);
        Color st_vec{};
        read_native(mp, property_id("_Tex_ST"), &st_vec);
        expect(st_vec.r == 2.0f && st_vec.g == 3.0f && st_vec.b == 0.0f && st_vec.a == 0.0f,
               "GetVector(_Tex_ST) reads TextureScaleAndOffset");
        const Color new_st{4.0f, 5.0f, 0.5f, -0.25f};
        set_vec(mp, property_id("_Tex_ST"), &new_st);
        Vector4 got_st{};
        get_st(mp, t, &got_st);
        expect(got_st.x == 4.0f && got_st.y == 5.0f && got_st.z == 0.5f && got_st.w == -0.25f,
               "SetVector(_Tex_ST) updates TextureScaleAndOffset");
        set_q(mp, 2600);
        copy_props(managed::cached_ptr(copy), mp);
        expect(get_q(managed::cached_ptr(copy)) == 2600, "CopyPropertiesFromMaterial copies renderQueue");

        // MaterialPropertyBlock HasFloat vs HasInt separation and exact 32-bit Integer storage.
        auto mpb_new = icall<intptr_t (*)()>("UnityEngine.MaterialPropertyBlock::CreateImpl()");
        auto mpb_del = icall<void (*)(intptr_t)>("UnityEngine.MaterialPropertyBlock::DestroyImpl(System.IntPtr)");
        auto mpb_set_f = icall<void (*)(intptr_t, int32_t, float)>(
            "UnityEngine.MaterialPropertyBlock::SetFloatImpl_Injected(System.IntPtr,System.Int32,System.Single)");
        auto mpb_set_i = icall<void (*)(intptr_t, int32_t, int32_t)>(
            "UnityEngine.MaterialPropertyBlock::SetIntImpl_Injected(System.IntPtr,System.Int32,System.Int32)");
        auto mpb_get_i = icall<int32_t (*)(intptr_t, int32_t)>(
            "UnityEngine.MaterialPropertyBlock::GetIntImpl_Injected(System.IntPtr,System.Int32)");
        auto mpb_has_f = icall<bool (*)(intptr_t, int32_t)>(
            "UnityEngine.MaterialPropertyBlock::HasFloatImpl_Injected(System.IntPtr,System.Int32)");
        auto mpb_has_i = icall<bool (*)(intptr_t, int32_t)>(
            "UnityEngine.MaterialPropertyBlock::HasIntImpl_Injected(System.IntPtr,System.Int32)");
        intptr_t b = mpb_new();
        mpb_set_f(b, g, 1.5f);
        mpb_set_i(b, big_id, 16777219);
        expect(mpb_has_f(b, g) && !mpb_has_i(b, g) && !mpb_has_f(b, big_id) && mpb_has_i(b, big_id) &&
                   mpb_get_i(b, big_id) == 16777219,
               "MPB distinguishes Float vs exact 32-bit Int properties");
        mpb_del(b);

        // Global Shader integer precision (SetGlobalIntImpl / GetGlobalIntImpl).
        auto set_glob_i = icall<void (*)(int32_t, int32_t)>("UnityEngine.Shader::SetGlobalIntImpl(System.Int32,System.Int32)");
        auto get_glob_i = icall<int32_t (*)(int32_t)>("UnityEngine.Shader::GetGlobalIntImpl(System.Int32)");
        const int32_t glob_big = property_id("_GlobalBigInt");
        set_glob_i(glob_big, 16777217);
        expect(get_glob_i(glob_big) == 16777217, "Shader SetGlobalInt/GetGlobalInt preserves exact 32-bit int > 2^24");
        set_glob_i(glob_big, -123456789);
        expect(get_glob_i(glob_big) == -123456789, "Shader SetGlobalInt/GetGlobalInt preserves negative 32-bit int");

        // Unity 2020 shaders (has_keyword_space == false) accept arbitrary enabled keywords;
        // Unity 2021.2+ shaders (has_keyword_space == true) filter IsKeywordEnabled to shader keyword_names.
        auto en_kw = icall<void (*)(intptr_t, managed::ManagedSpanWrapper*)>(
            "UnityEngine.Material::EnableKeyword_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)");
        auto is_kw = icall<bool (*)(intptr_t, managed::ManagedSpanWrapper*)>(
            "UnityEngine.Material::IsKeywordEnabled_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)");
        auto kw_mat_native = new Material();
        auto kw_sh = new Shader();
        kw_sh->data = std::make_shared<ShaderData>();
        kw_sh->data->ok = true;
        kw_sh->data->keyword_names = {"KW_DECL"};
        kw_sh->data->has_keyword_space = false;  // Unity 2020 shader
        kw_mat_native->shader = kw_sh;
        const intptr_t kw_mp = reinterpret_cast<intptr_t>(kw_mat_native);
        const uint16_t kw_custom[] = {'K', 'W', '_', 'A', 'R', 'B'};
        managed::ManagedSpanWrapper kw_span{const_cast<uint16_t*>(kw_custom), 6};
        en_kw(kw_mp, &kw_span);
        expect(is_kw(kw_mp, &kw_span), "Unity 2020 shader (no keyword space) reports arbitrary enabled keyword true");
        kw_sh->data->has_keyword_space = true;  // Unity 2021.2+ / 6000 shader
        expect(!is_kw(kw_mp, &kw_span), "Unity 2021.2+ shader filters IsKeywordEnabled to declared keyword_names");

        // A8_UNorm is sample-only (not renderable on D3D11).
        expect(fmt::supported(fmt::A8_UNorm, 0) && !fmt::supported(fmt::A8_UNorm, 0x10),
               "A8_UNorm supports sampling but not Render usage");
    }

    icall<void (*)(Obj, Obj)>("UnityEngine.Material::set_shader(UnityEngine.Shader)")(copy, nullptr);
    expect(!get_shader(copy) && get_shader(m) == s, "a copy has independent shader state");

    // Unity 2020 Material texture ST, enableInstancing, and float/vector/color/matrix array properties.
    {
        auto set_off = icall<void (*)(Obj, int32_t, const Vector2*)>(
            "UnityEngine.Material::SetTextureOffsetImpl_Injected(System.Int32,UnityEngine.Vector2&)");
        auto set_scale = icall<void (*)(Obj, int32_t, const Vector2*)>(
            "UnityEngine.Material::SetTextureScaleImpl_Injected(System.Int32,UnityEngine.Vector2&)");
        auto get_st = icall<void (*)(Obj, int32_t, Vector4*)>(
            "UnityEngine.Material::GetTextureScaleAndOffsetImpl_Injected(System.Int32,UnityEngine.Vector4&)");
        Vector2 sc{2.0f, 3.0f}, off{0.25f, -0.5f};
        Vector4 st{};
        set_scale(m, t, &sc);
        set_off(m, t, &off);
        get_st(m, t, &st);
        expect(st.x == 2.0f && st.y == 3.0f && st.z == 0.25f && st.w == -0.5f,
               "direct Material texture scale and offset round-trip through GetTextureScaleAndOffsetImpl_Injected");

        auto set_inst = icall<void (*)(Obj, bool)>("UnityEngine.Material::set_enableInstancing(System.Boolean)");
        set_inst(m, true);
        auto* native_m = object_cast<Material>(managed::cached_ptr(m));
        expect(native_m && native_m->enable_instancing, "set_enableInstancing updates Material");

        auto set_fa = icall<void (*)(Obj, int32_t, Il2CppArray*, int32_t)>(
            "UnityEngine.Material::SetFloatArrayImpl(System.Int32,System.Single[],System.Int32)");
        auto get_fa_cnt = icall<int32_t (*)(Obj, int32_t)>("UnityEngine.Material::GetFloatArrayCountImpl(System.Int32)");
        auto get_fa = icall<Il2CppArray* (*)(Obj, int32_t)>("UnityEngine.Material::GetFloatArrayImpl(System.Int32)");
        const int32_t p_floats = property_id("_Weights");
        float fin[3] = {1.5f, -2.0f, 4.25f};
        FakeArray fa_in{fin, 3};
        expect(get_fa_cnt(m, p_floats) == 0 && !get_fa(m, p_floats), "unset float array has count 0 and returns null");
        set_fa(m, p_floats, fa_in.managed(), 3);
        Il2CppArray* fa_out = get_fa(m, p_floats);
        const float* fout = fa_out ? static_cast<const float*>(managed::array_data(fa_out)) : nullptr;
        const PropValue* pv_f = native_m->props.find(p_floats);
        expect(get_fa_cnt(m, p_floats) == 3 && fa_out && il2cpp::il2cpp_array_length(fa_out) == 3 && fout &&
                   fout[0] == 1.5f && fout[1] == -2.0f && fout[2] == 4.25f && pv_f && pv_f->array_size() == 12 &&
                   pv_f->array_data()[4] == -2.0f,
               "Material float array stores 4-float-strided CB data and round-trips");

        auto set_va = icall<void (*)(Obj, int32_t, Il2CppArray*, int32_t)>(
            "UnityEngine.Material::SetVectorArrayImpl(System.Int32,UnityEngine.Vector4[],System.Int32)");
        auto get_va_cnt = icall<int32_t (*)(Obj, int32_t)>("UnityEngine.Material::GetVectorArrayCountImpl(System.Int32)");
        auto get_va = icall<Il2CppArray* (*)(Obj, int32_t)>("UnityEngine.Material::GetVectorArrayImpl(System.Int32)");
        const int32_t p_vecs = property_id("_Offsets");
        Vector4 vin[2] = {{1, 2, 3, 4}, {5, 6, 7, 8}};
        FakeArray va_in{vin, 2};
        set_va(m, p_vecs, va_in.managed(), 2);
        Il2CppArray* va_out = get_va(m, p_vecs);
        const auto* vout = va_out ? static_cast<const Vector4*>(managed::array_data(va_out)) : nullptr;
        expect(get_va_cnt(m, p_vecs) == 2 && va_out && il2cpp::il2cpp_array_length(va_out) == 2 && vout &&
                   std::memcmp(vin, vout, sizeof(vin)) == 0,
               "Material vector array round-trips");

        auto set_ca = icall<void (*)(Obj, int32_t, Il2CppArray*, int32_t)>(
            "UnityEngine.Material::SetColorArrayImpl(System.Int32,UnityEngine.Color[],System.Int32)");
        auto get_ca_cnt = icall<int32_t (*)(Obj, int32_t)>("UnityEngine.Material::GetColorArrayCountImpl(System.Int32)");
        auto get_ca = icall<Il2CppArray* (*)(Obj, int32_t)>("UnityEngine.Material::GetColorArrayImpl(System.Int32)");
        const int32_t p_cols = property_id("_Palette");
        Color cin[2] = {{0.1f, 0.2f, 0.3f, 0.4f}, {0.5f, 0.6f, 0.7f, 0.8f}};
        FakeArray ca_in{cin, 2};
        set_ca(m, p_cols, ca_in.managed(), 2);
        Il2CppArray* ca_out = get_ca(m, p_cols);
        const auto* cout = ca_out ? static_cast<const Color*>(managed::array_data(ca_out)) : nullptr;
        expect(get_ca_cnt(m, p_cols) == 2 && ca_out && il2cpp::il2cpp_array_length(ca_out) == 2 && cout &&
                   std::memcmp(cin, cout, sizeof(cin)) == 0,
               "Material color array round-trips");

        auto set_ma = icall<void (*)(Obj, int32_t, Il2CppArray*, int32_t)>(
            "UnityEngine.Material::SetMatrixArrayImpl(System.Int32,UnityEngine.Matrix4x4[],System.Int32)");
        const int32_t p_mats = property_id("_Bones");
        Matrix4 min[2] = {Matrix4::identity(), matrix};
        FakeArray ma_in{min, 2};
        set_ma(m, p_mats, ma_in.managed(), 2);
        const PropValue* pv_m = native_m->props.find(p_mats);
        expect(pv_m && pv_m->type() == PropValue::Type::Array && pv_m->array_size() == 32 &&
                   std::memcmp(pv_m->array_data() + 16, matrix.m, sizeof(matrix.m)) == 0,
               "Material matrix array stores 16 floats per element");

        // ComputeBuffer stubs are callable and safe no-ops.
        icall<void (*)(Obj, int32_t, Obj)>("UnityEngine.Material::SetBufferImpl(System.Int32,UnityEngine.ComputeBuffer)")(
            m, p_floats, nullptr);
        icall<void (*)(Obj, int32_t, Obj, int32_t, int32_t)>(
            "UnityEngine.Material::SetConstantBufferImpl(System.Int32,UnityEngine.ComputeBuffer,System.Int32,System.Int32)")(
            m, p_floats, nullptr, 0, 64);
    }

    // Unity 2020 Shader & ShaderKeyword icalls.
    {
        auto tag_direct = icall<int32_t (*)(Il2CppString*)>("UnityEngine.Shader::TagToID(System.String)");
        auto tag_injected = icall<int32_t (*)(managed::ManagedSpanWrapper*)>(
            "UnityEngine.Shader::TagToID_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)");
        Text rtype{'R', 'e', 'n', 'd', 'e', 'r', 'T', 'y', 'p', 'e'};
        managed::ManagedSpanWrapper span{rtype.data(), int32_t(rtype.size())};
        expect(tag_direct(text(rtype)) == tag_injected(&span) && tag_direct(text(rtype)) > 0,
               "Shader.TagToID shares the native TagToID table");

        auto set_lod = icall<void (*)(Obj, int32_t)>("UnityEngine.Shader::set_maximumLOD(System.Int32)");
        set_lod(s, 300);
        expect(shader->maximum_lod == 300, "Shader.set_maximumLOD updates native shader");

        auto disable_batch = icall<int32_t (*)(Obj)>("UnityEngine.Shader::get_disableBatching()");
        expect(disable_batch(s) == 0, "default shader disableBatching is False (0)");
        shader->data->subshaders[0].tags["DisableBatching"] = "True";
        expect(disable_batch(s) == 1, "DisableBatching=True returns 1");
        shader->data->subshaders[0].tags["DisableBatching"] = "LODFading";
        expect(disable_batch(s) == 2, "DisableBatching=LODFading returns 2");

        icall<void (*)(int32_t, Obj, int32_t, int32_t)>(
            "UnityEngine.Shader::SetGlobalConstantBufferImpl(System.Int32,UnityEngine.ComputeBuffer,System.Int32,System.Int32)")(
            g, nullptr, 0, 64);

        auto kw_idx =
            icall<int32_t (*)(Il2CppString*)>("UnityEngine.Rendering.ShaderKeyword::GetGlobalKeywordIndex(System.String)");
        Text kw_a{'F', 'O', 'G', '_', 'E', 'X', 'P'}, kw_b{'S', 'H', 'A', 'D', 'O', 'W', 'S'};
        const int32_t ia = kw_idx(text(kw_a)), ib = kw_idx(text(kw_b));
        expect(ia >= 0 && ib >= 0 && ia != ib && kw_idx(text(kw_a)) == ia && kw_idx(nullptr) == -1,
               "ShaderKeyword.GetGlobalKeywordIndex assigns stable distinct indices");
    }

    if (device()) {
        auto* rt = new RenderTexture();
        rt->width = rt->height = 8;
        Obj dst = wrapper(rt);
        auto blit = icall<void (*)(Obj, Obj)>("UnityEngine.Graphics::Blit2(UnityEngine.Texture,UnityEngine.RenderTexture)");
        auto draw = icall<void (*)(Obj, Obj, Obj, int32_t, bool)>(
            "UnityEngine.Graphics::Internal_BlitMaterial5(UnityEngine.Texture,UnityEngine.RenderTexture,UnityEngine.Material,System.Int32,System.Boolean)");
        blit(src, dst);
        expect(active_target() == rt, "copy blit binds the destination");
        draw(src, nullptr, m, 0, false);
        expect(active_target() == rt && get_tex(m, property_id("_MainTex")) == src, "material blit restores the target");
        draw(src, nullptr, m, -1, true);
        expect(!active_target(), "material blit can leave the screen active");
    }
    return failures ? 1 : 0;
}
