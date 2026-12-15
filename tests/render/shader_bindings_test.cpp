// Direct Unity 2020 icalls use managed wrappers. The fake runtime keeps m_CachedPtr at offset zero.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "render/renderer.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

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

using Text = std::basic_string<Il2CppChar>;
Il2CppString* text(Text& value) { return reinterpret_cast<Il2CppString*>(&value); }
}  // namespace

int main() {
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
    prop.def[0] = 0.25f;
    shader->data->build_property_index();
    auto index = icall<int32_t (*)(Obj, Il2CppString*)>("UnityEngine.Shader::FindPropertyIndex(System.String)");
    auto name = icall<Il2CppString* (*)(Obj, int32_t)>("UnityEngine.Shader::GetPropertyName(UnityEngine.Shader,System.Int32)");
    auto name_id = icall<int32_t (*)(Obj, int32_t)>("UnityEngine.Shader::GetPropertyNameId(UnityEngine.Shader,System.Int32)");
    expect(index(s, text(gain)) == 0 && index(s, text(tex)) == -1 && name_id(s, 0) == g && id(name(s, 0)) == g,
           "shader property names, indices and IDs agree");

    Obj m = wrapper(), src = wrapper(new Texture2D());
    icall<void (*)(Obj, Obj)>("UnityEngine.Material::CreateWithShader(UnityEngine.Material,UnityEngine.Shader)")(m, s);
    auto get_shader = icall<Obj (*)(Obj)>("UnityEngine.Material::get_shader()");
    auto get_float = icall<float (*)(Obj, int32_t)>("UnityEngine.Material::GetFloatImpl(System.Int32)");
    auto get_tex = icall<Obj (*)(Obj, int32_t)>("UnityEngine.Material::GetTextureImpl(System.Int32)");
    auto set_global = icall<void (*)(int32_t, Obj)>("UnityEngine.Shader::SetGlobalTextureImpl(System.Int32,UnityEngine.Texture)");
    auto get_global = icall<Obj (*)(int32_t)>("UnityEngine.Shader::GetGlobalTextureImpl(System.Int32)");
    expect(get_shader(m) == s && get_float(m, g) == 0.25f, "constructor binds the wrapper and applies defaults");
    icall<void (*)(Obj, int32_t, float)>("UnityEngine.Material::SetFloatImpl(System.Int32,System.Single)")(m, g, 2.5f);
    icall<void (*)(Obj, int32_t, Obj)>("UnityEngine.Material::SetTextureImpl(System.Int32,UnityEngine.Texture)")(m, t, src);
    set_global(t, src);
    expect(get_global(t) == src && get_tex(m, t) == src && get_float(m, g) == 2.5f, "wrapper identity and float value");
    set_global(t, nullptr);
    expect(!get_global(t) && get_tex(m, t) == src, "clearing a global leaves the material alone");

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
