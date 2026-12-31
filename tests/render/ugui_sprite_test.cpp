#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include <algorithm>

#include "core/object.h"
#include "player/player.h"
#include "render/crunch.h"
#include "render/formats.h"
#include "render/material.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/sprite.h"
#include "render/ui.h"
#include "test_runner.h"

namespace {

int g_failures = 0;

void expect(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        g_failures++;
    }
}

bool near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

void test_alpha8_and_r8_formats() {
    using namespace radical::render;
    const uint8_t src[4] = {0, 64, 192, 255};

    radical::gfx::Format fmt_out = radical::gfx::Format::RGBA8;
    std::vector<uint8_t> out;
    expect(fmt::decode(fmt::tex::Alpha8, 2, 2, 1, src, sizeof(src), fmt_out, out), "Alpha8 decodes");
    expect(fmt_out == radical::gfx::Format::A8, "Alpha8 uses native gfx::Format::A8");
    expect(out.size() == 4, "Alpha8 mip 0 is 4 bytes (1 bpp)");
    expect(std::memcmp(out.data(), src, 4) == 0, "Alpha8 preserves texel bytes");

    out.clear();
    expect(fmt::decode(fmt::tex::R8, 2, 2, 1, src, sizeof(src), fmt_out, out), "R8 decodes");
    expect(fmt_out == radical::gfx::Format::R8, "R8 uses native gfx::Format::R8");
    expect(out.size() == 4, "R8 mip 0 is 4 bytes");
    expect(std::memcmp(out.data(), src, 4) == 0, "R8 preserves texel bytes");

    out.clear();
    const uint8_t junk[16] = {0};
    expect(!crunch::decode(junk, sizeof(junk), 0, 0, 1, fmt_out, out), "crunch::decode rejects truncated input");
}

void test_rect_transform_local_position() {
    using namespace radical;
    auto* parent_go = new GameObject();
    parent_go->name = "Parent";
    auto* parent_rt = new RectTransform();
    parent_go->add_component(parent_rt);
    parent_rt->anchor_min = {0.0f, 0.0f};
    parent_rt->anchor_max = {0.0f, 0.0f};
    parent_rt->pivot = {0.5f, 0.5f};
    parent_rt->size_delta = {1920.0f, 1080.0f};

    auto* child_go = new GameObject();
    child_go->name = "Child";
    auto* child_rt = new RectTransform();
    child_go->add_component(child_rt);
    child_rt->set_parent(parent_rt, false);
    child_rt->anchor_min = {1.0f, 0.5f};
    child_rt->anchor_max = {1.0f, 0.5f};
    child_rt->pivot = {0.5f, 0.5f};
    child_rt->anchored_position = {-200.0f, 50.0f};
    child_rt->size_delta = {300.0f, 80.0f};

    // Parent rect is [-960, 960] x [-540, 540]; anchor (1.0, 0.5) is at (960, 0).
    // Child anchored_position (-200, 50) -> effective local position (760, 50, 0).
    Vector3 eff = child_rt->effective_local_position();
    expect(near(eff.x, 760.0f) && near(eff.y, 50.0f) && near(eff.z, 0.0f),
           "RectTransform effective_local_position incorporates parent rect and anchors");

    // Round-trip via set_local_position updates anchored_position and preserves z.
    child_rt->set_local_position({500.0f, -100.0f, 12.5f});
    expect(near(child_rt->anchored_position.x, -460.0f) && near(child_rt->anchored_position.y, -100.0f),
           "RectTransform set_local_position updates anchored_position");
    Vector3 eff2 = child_rt->effective_local_position();
    expect(near(eff2.x, 500.0f) && near(eff2.y, -100.0f) && near(eff2.z, 12.5f),
           "RectTransform set_local_position round-trips through effective_local_position");

    retire_object(child_go);
    retire_object(parent_go);
    flush_graveyard();
}

// RectTransformUtility.RectangleContainsScreenPoint where the drawn quad isn't the rect's own world
// rotation: a rect turned 45 degrees about Y under a parent scaled (2, 1, 1). Seen along +z (an overlay
// canvas, no camera), its 100-unit width covers 500 +- 2 * 50 * cos 45 (about 70.7) on screen.
void test_rect_contains_screen_point_tilted_under_scale() {
    using namespace radical;
    auto* parent_go = new GameObject();
    Transform* parent = parent_go->transform();
    if (!parent) {
        parent = new Transform();
        parent_go->add_component(parent);
    }
    parent->local_position = {500.0f, 300.0f, 0.0f};
    parent->local_scale = {2.0f, 1.0f, 1.0f};

    auto* child_go = new GameObject();
    auto* child = new RectTransform();
    child_go->add_component(child);
    child->set_parent(parent, false);
    child->anchor_min = child->anchor_max = {0.5f, 0.5f};
    child->pivot = {0.5f, 0.5f};
    child->anchored_position = {0.0f, 0.0f};
    child->size_delta = {100.0f, 100.0f};
    const float s = std::sin(3.14159265f / 8.0f), c = std::cos(3.14159265f / 8.0f);
    child->local_rotation = {0.0f, s, 0.0f, c};  // 45 degrees about Y

    const Vector4 none{0, 0, 0, 0};
    // 60 px right of centre is local x = 60 / (2 cos 45) = 42.4: inside. (A plane from the world
    // rotation alone puts it at 63.6, outside.)
    expect(render::rect_contains_screen_point(child, {560.0f, 300.0f}, nullptr, none),
           "tilted rect under non-uniform scale: a visible pixel hits");
    expect(render::rect_contains_screen_point(child, {440.0f, 300.0f}, nullptr, none),
           "tilted rect under non-uniform scale: the mirrored pixel hits");
    expect(!render::rect_contains_screen_point(child, {575.0f, 300.0f}, nullptr, none),
           "tilted rect under non-uniform scale: past the edge (local x 53) misses");
    expect(!render::rect_contains_screen_point(child, {560.0f, 300.0f}, nullptr, {0.0f, 0.0f, 10.0f, 0.0f}),
           "raycastPadding's right inset (10) shrinks the rect past local x 42.4");

    // Turned 90 degrees about Y, the rect is edge-on to a +z ray: parallel, no hit.
    const float h = std::sqrt(0.5f);
    child->set_local_rotation({0.0f, h, 0.0f, h});
    expect(!render::rect_contains_screen_point(child, {500.0f, 300.0f}, nullptr, none),
           "a ray parallel to the rect's plane misses");

    retire_object(child_go);
    retire_object(parent_go);
    flush_graveyard();
}

void test_mesh_submesh_and_bounds() {
    using namespace radical::render;
    auto* m = new Mesh();
    expect(m->submesh_count() == 1, "a new Mesh has one submesh, as Unity's");
    m->clear(false);
    expect(m->submesh_count() == 1 && !m->indices(0), "Mesh::clear leaves one empty submesh, as Unity's");

    const float verts[9] = {-2.0f, -1.0f, 0.0f, 4.0f, 3.0f, 1.0f, 0.0f, 5.0f, -1.0f};
    m->set_channel(0, radical::gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(verts), 3);
    // VertexHelper.FillMesh sets vertices before calling SetTriangles(indices, 0).
    expect(m->submesh_count() >= 1, "Mesh::set_channel(0) ensures at least 1 submesh for SetTriangles(0)");

    m->recalculate_bounds();
    expect(near(m->center.x, 1.0f) && near(m->center.y, 2.0f) && near(m->center.z, 0.0f),
           "Mesh::recalculate_bounds center without indices");
    expect(near(m->extents.x, 3.0f) && near(m->extents.y, 3.0f) && near(m->extents.z, 1.0f),
           "Mesh::recalculate_bounds extents without indices");

    const uint32_t idx[3] = {0, 1, 2};
    m->set_indices(0, 0, idx, 3, true, 0);
    expect(m->submesh_count() == 1, "Mesh::set_indices(0) preserves submesh_count == 1");
    radical::retire_object(m);
    radical::flush_graveyard();
}

void test_canvas_renderer_and_sprite_lifecycle() {
    using namespace radical;
    using namespace radical::render;

    auto* tex = new Texture2D();
    tex->width = 256;
    tex->height = 128;

    auto* sp = new Sprite();
    sp->name = "TestSprite";
    sp->texture = tex;
    sp->rect = {32.0f, 16.0f, 64.0f, 32.0f};
    sp->texture_rect = sp->rect;
    sp->border = {8.0f, 4.0f, 8.0f, 4.0f};
    sp->pixels_per_unit = 100.0f;
    sp->pivot_norm = {0.5f, 0.5f};
    sp->build_fallback_quad();

    Vector4 outer = sp->outer_uvs();
    Vector4 inner = sp->inner_uvs();
    expect(near(outer.x, 32.0f / 256.0f) && near(outer.y, 16.0f / 128.0f) &&
               near(outer.z, 96.0f / 256.0f) && near(outer.w, 48.0f / 128.0f),
           "Sprite::outer_uvs normalizes rect against texture size");
    expect(near(inner.x, 40.0f / 256.0f) && near(inner.y, 20.0f / 128.0f) &&
               near(inner.z, 88.0f / 256.0f) && near(inner.w, 44.0f / 128.0f),
           "Sprite::inner_uvs insets border");
    expect(sp->positions.size() == 4 && sp->indices.size() == 6, "Sprite::build_fallback_quad builds 4 verts / 6 indices");

    auto* sr_go = new GameObject();
    sr_go->name = "SpriteObj";
    auto* sr = new SpriteRenderer();
    sr_go->add_component(sr);
    sr->sprite = sp;

    // PropertySheet::erase removes an entry cleanly.
    PropertySheet sheet;
    int32_t pid = property_id("_Tint");
    const float red[4] = {1, 0, 0, 1};
    sheet.set_vector(pid, red);
    expect(sheet.find(pid) != nullptr, "PropertySheet stores property");
    sheet.erase(pid);
    expect(sheet.find(pid) == nullptr, "PropertySheet::erase removes property");

    // PropertySheet sorted binary-search path (>8 properties inserted out of order) and ShaderData::property_index.
    {
        PropertySheet big;
        std::vector<int32_t> ids;
        for (int i = 0; i < 32; i++) ids.push_back(property_id("_SortedProp_" + std::to_string(i)));
        // Insert in scrambled order so both linear (<=8) and binary-search (>8) paths are exercised.
        for (int i = 31; i >= 0; i -= 2) big.set_float(ids[size_t(i)], float(i) + 0.25f);
        for (int i = 0; i < 32; i += 2) big.set_float(ids[size_t(i)], float(i) + 0.25f);
        bool all_found = big.all().size() == 32;
        for (size_t i = 1; i < big.all().size(); i++)
            if (big.all()[i - 1].first >= big.all()[i].first) all_found = false;
        for (int i = 0; i < 32; i++) {
            const PropValue* v = big.find(ids[size_t(i)]);
            if (!v || v->as_float() != float(i) + 0.25f) all_found = false;
        }
        expect(all_found, "PropertySheet stays sorted and finds all 32 entries via binary search");
        expect(big.find(property_id("_SortedProp_Missing")) == nullptr,
               "PropertySheet binary search returns null for absent property");
        expect(big.erase(ids[15]) && big.find(ids[15]) == nullptr && big.all().size() == 31,
               "PropertySheet::erase removes entry from sorted table");

        ShaderData sd;
        for (int i = 0; i < 20; i++) {
            ShaderProperty sp;
            sp.name = "_ShProp_" + std::to_string(i);
            sp.prop = ids[size_t(19 - i)];
            sp.def[0] = float(i);
            sd.properties.push_back(std::move(sp));
        }
        // Duplicate property id later in the list: must still return the first declaration.
        {
            ShaderProperty dup;
            dup.name = "_ShProp_Dup";
            dup.prop = ids[5];
            dup.def[0] = 999.0f;
            sd.properties.push_back(std::move(dup));
        }
        // Fallback linear scan before build_property_index().
        expect(sd.property(ids[5]) && sd.property(ids[5])->def[0] == 14.0f,
               "ShaderData::property falls back to linear scan when unindexed");
        sd.build_property_index();
        bool idx_ok = true;
        for (int i = 0; i < 20; i++) {
            const ShaderProperty* p = sd.property(ids[size_t(19 - i)]);
            if (!p || p->def[0] != float(i)) idx_ok = false;
        }
        expect(idx_ok && sd.property(ids[5])->def[0] == 14.0f && sd.property(ids[25]) == nullptr,
               "ShaderData::property indexed lookup matches first declaration and returns null on miss");
    }

    // Compact PropValue copy/move/overwrite across Matrix, Array, Texture and Float variants.
    {
        PropertySheet s1;
        const int32_t id_m = property_id("_TestMat");
        const int32_t id_a = property_id("_TestArr");
        const int32_t id_t = property_id("_TestTex");
        float mat[16] = {};
        for (int i = 0; i < 16; i++) mat[i] = float(i + 1);
        const float arr[8] = {1, 2, 3, 4, 5, 6, 7, 8};
        const float st[4] = {2, 3, 0.25f, 0.5f};
        s1.set_matrix(id_m, mat);
        s1.set_array(id_a, arr, 8);
        s1.set_texture(id_t, tex);
        s1.set_texture_st(id_t, st);

        PropertySheet s2 = s1;  // deep copy
        float out_m[16] = {}, out_st[4] = {};
        s2.find(id_m)->copy_matrix(out_m);
        s2.find(id_t)->copy_st(out_st);
        expect(out_m[15] == 16.0f && s2.find(id_m)->heap_bytes() == 64, "PropValue Matrix deep copy");
        expect(s2.find(id_a)->array_size() == 8 && s2.find(id_a)->array_data()[7] == 8.0f, "PropValue Array deep copy");
        expect(s2.find(id_t)->texture() == tex && out_st[0] == 2.0f && out_st[3] == 0.5f, "PropValue Texture + ST");

        // Overwriting heap-backed variants with Float frees heap storage cleanly.
        s2.set_float(id_m, 42.0f);
        s2.set_float(id_a, 7.5f);
        expect(s2.find(id_m)->as_float() == 42.0f && s2.find(id_m)->heap_bytes() == 0, "PropValue Matrix->Float overwrite");
        expect(s2.find(id_a)->as_float() == 7.5f && s2.find(id_a)->heap_bytes() == 0, "PropValue Array->Float overwrite");
        // Original sheet untouched.
        s1.find(id_m)->copy_matrix(out_m);
        expect(out_m[15] == 16.0f && s1.find(id_a)->array_data()[7] == 8.0f, "PropValue copy independence");

        // Array capacity reuse: shrinking and regrowing within capacity reuses the allocation.
        const float* arr_ptr = s1.find(id_a)->array_data();
        const float arr4[4] = {10, 20, 30, 40};
        s1.set_array(id_a, arr4, 4);
        expect(s1.find(id_a)->array_size() == 4 && s1.find(id_a)->array_data() == arr_ptr &&
                   s1.find(id_a)->array_data()[3] == 40.0f && s1.find(id_a)->heap_bytes() == 8 * sizeof(float),
               "PropValue Array shrinks in-place without realloc");
        s1.set_array(id_a, arr, 8);
        expect(s1.find(id_a)->array_size() == 8 && s1.find(id_a)->array_data() == arr_ptr,
               "PropValue Array regrows within capacity without realloc");
        const float arr12[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
        s1.set_array(id_a, arr12, 12);
        expect(s1.find(id_a)->array_size() == 12 && s1.find(id_a)->array_data()[11] == 12.0f &&
                   s1.find(id_a)->heap_bytes() == 12 * sizeof(float),
               "PropValue Array grows past capacity cleanly");
        expect(s1.find(id_m)->type() == PropValue::Type::Matrix && s1.find(id_a)->type() == PropValue::Type::Array,
               "PropValue::type() reports active variant");
    }

    // Material::compute_crc caching and PropertySheet::version invalidation across all mutations.
    {
        auto* sh_a = new Shader();
        auto* sh_b = new Shader();
        auto* tex_a = new Texture2D();
        auto* tex_b = new Texture2D();
        auto* m1 = new Material();
        auto* m2 = new Material();
        const int32_t id_f = property_id("_CrcFloat");
        const int32_t id_v = property_id("_CrcVec");
        const int32_t id_m = property_id("_CrcMat");
        const int32_t id_t = property_id("_CrcTex");
        const int32_t id_a = property_id("_CrcArr");

        m1->shader = sh_a;
        m2->shader = sh_a;
        const int32_t crc0 = m1->compute_crc();
        expect(crc0 == m1->compute_crc(), "Material::compute_crc is stable across cached calls");
        expect(crc0 == m2->compute_crc(), "Identical materials produce identical CRC");

        // No-op writes with the same value do not bump version.
        m1->props.set_float(id_f, 1.5f);
        const uint64_t ver_after_f = m1->props.version();
        const int32_t crc_f1 = m1->compute_crc();
        expect(crc_f1 != crc0, "Material::compute_crc changes after set_float");
        m1->props.set_float(id_f, 1.5f);
        expect(m1->props.version() == ver_after_f && m1->compute_crc() == crc_f1,
               "PropertySheet::set_float no-op preserves version and cached CRC");
        m1->props.set_float(id_f, 2.5f);
        const int32_t crc_f2 = m1->compute_crc();
        expect(crc_f2 != crc_f1, "Material::compute_crc invalidates on float change");

        const float v1[4] = {1, 2, 3, 4};
        const float v2[4] = {1, 2, 3, 5};
        m1->props.set_vector(id_v, v1);
        const uint64_t ver_after_v = m1->props.version();
        const int32_t crc_v1 = m1->compute_crc();
        m1->props.set_vector(id_v, v1);
        expect(m1->props.version() == ver_after_v, "PropertySheet::set_vector no-op preserves version");
        m1->props.set_vector(id_v, v2);
        const int32_t crc_v2 = m1->compute_crc();
        expect(crc_v2 != crc_v1, "Material::compute_crc invalidates on vector change");

        float mat1[16] = {};
        float mat2[16] = {};
        mat1[0] = 1.0f;
        mat2[0] = 2.0f;
        m1->props.set_matrix(id_m, mat1);
        const int32_t crc_m1 = m1->compute_crc();
        m1->props.set_matrix(id_m, mat2);
        const int32_t crc_m2 = m1->compute_crc();
        expect(crc_m2 != crc_m1, "Material::compute_crc invalidates on matrix change");

        m1->props.set_texture(id_t, tex_a);
        const uint64_t ver_after_t = m1->props.version();
        const int32_t crc_t1 = m1->compute_crc();
        m1->props.set_texture(id_t, tex_a);
        expect(m1->props.version() == ver_after_t, "PropertySheet::set_texture no-op preserves version");
        const float st1[4] = {2, 2, 0.5f, 0.25f};
        m1->props.set_texture_st(id_t, st1);
        const uint64_t ver_after_st = m1->props.version();
        const int32_t crc_st = m1->compute_crc();
        expect(crc_st != crc_t1, "Material::compute_crc invalidates on texture ST change");
        m1->props.set_texture_st(id_t, st1);
        expect(m1->props.version() == ver_after_st, "PropertySheet::set_texture_st no-op preserves version");
        m1->props.set_texture(id_t, tex_b);
        const int32_t crc_t2 = m1->compute_crc();
        expect(crc_t2 != crc_st, "Material::compute_crc invalidates on texture change");

        // Destroying a bound texture clears it via forget_texture and invalidates the CRC cache.
        delete tex_b;
        const int32_t crc_t_null = m1->compute_crc();
        expect(crc_t_null != crc_t2, "Material::compute_crc invalidates when bound texture is destroyed");

        const float arr1[4] = {1, 2, 3, 4};
        const float arr2[2] = {1, 2};
        m1->props.set_array(id_a, arr1, 4);
        const int32_t crc_a1 = m1->compute_crc();
        m1->props.set_array(id_a, arr2, 2);
        const int32_t crc_a2 = m1->compute_crc();
        expect(crc_a2 != crc_a1, "Material::compute_crc invalidates on array change");

        // Erase and copy assignment invalidate cached CRC even if source version matches target's old version.
        expect(m1->props.erase(id_a), "PropertySheet::erase returns true for present property");
        const int32_t crc_erased = m1->compute_crc();
        expect(crc_erased != crc_a2, "Material::compute_crc invalidates on erase");

        m2->props.set_float(id_f, 99.0f);
        const int32_t crc_m2_before = m2->compute_crc();
        m2->props = m1->props;
        expect(m2->compute_crc() == crc_erased && m2->compute_crc() != crc_m2_before,
               "Material::compute_crc invalidates on PropertySheet copy assignment");

        // Shader change and shader destruction invalidate cached CRC.
        m1->shader = sh_b;
        const int32_t crc_sh_b = m1->compute_crc();
        expect(crc_sh_b != crc_erased, "Material::compute_crc invalidates on shader change");
        delete sh_b;
        const int32_t crc_sh_null = m1->compute_crc();
        expect(m1->shader == nullptr && crc_sh_null != crc_sh_b,
               "Material::compute_crc invalidates when shader is destroyed");

        // Clear invalidates cached CRC.
        m1->props.clear();
        expect(m1->compute_crc() != crc_sh_null, "Material::compute_crc invalidates on PropertySheet::clear");

        delete m2;
        delete m1;
        delete tex_a;
        delete sh_a;
    }

    // Global keywords toggle cleanly.
    enable_global_keyword("TEST_KW_A");
    expect(is_global_keyword_enabled("TEST_KW_A"), "enable_global_keyword enables keyword");
    disable_global_keyword("TEST_KW_A");
    expect(!is_global_keyword_enabled("TEST_KW_A"), "disable_global_keyword disables keyword");

    // CanvasRenderer snapshots mesh data so subsequent Mesh mutations don't clobber UI geometry.
    auto* ui_go = new GameObject();
    ui_go->name = "UIObj";
    auto* cr = new CanvasRenderer();
    ui_go->add_component(cr);
    auto* mesh = new Mesh();
    const float v4[12] = {0, 0, 0, 0, 10, 0, 10, 10, 0, 10, 0, 0};
    const uint32_t i6[6] = {0, 1, 2, 0, 2, 3};
    mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(v4), 4);
    mesh->set_indices(0, 0, i6, 6, false, 0);
    cr->set_mesh(mesh);
    mesh->clear(false);
    expect(cr->data() && cr->data()->mesh_data.vertex_count == 4 && cr->data()->mesh_data.submeshes.size() == 1,
           "CanvasRenderer::set_mesh snapshots vertex and submesh data");

    // Retiring the Sprite clears SpriteRenderer::sprite via on_retire.
    retire_object(sp);
    expect(sr->sprite == nullptr, "Retiring Sprite clears referencing SpriteRenderer::sprite");

    retire_object(mesh);
    retire_object(ui_go);
    retire_object(sr_go);
    retire_object(tex);
    flush_graveyard();
}

bool has_component(const radical::GameObject* go, const radical::Component* c) {
    return std::find(go->components.begin(), go->components.end(), c) != go->components.end();
}

// Renderer-side components are attached the way assets/scene.cpp attaches a scene's components: the loader leaves
// game_object unset and the GameObject's loader calls add_component in m_Component order. (A loader that set
// game_object itself made add_component return early, so the renderer never entered go->components: GetComponent,
// Instantiate and Destroy(go) all missed it.) Retiring one must unlink it from go->components (on_retire overrides
// call Component::on_retire), or the list keeps a pointer the graveyard frees.
void test_renderer_components_lifetime() {
    using namespace radical;
    using namespace radical::render;

    auto make_go = [](const char* name) {
        auto* go = new GameObject();
        go->name = name;
        go->add_component(new Transform());
        return go;
    };

    // Every component class this PR adds, attached by its GameObject.
    auto* go = make_go("SpriteObj");
    auto* sr = new SpriteRenderer();
    auto* mf = new MeshFilter();
    auto* mr = new MeshRenderer();
    auto* sm = new SpriteMask();
    auto* cv = new Canvas();
    auto* cg = new CanvasGroup();
    auto* cr = new CanvasRenderer();
    const std::vector<Component*> added = {sr, mf, mr, sm, cv, cg, cr};
    for (Component* c : added) {
        expect(c->game_object == nullptr, "a loaded component starts without a GameObject");
        go->add_component(c);
    }
    bool all_attached = true;
    for (Component* c : added) all_attached = all_attached && c->game_object == go && has_component(go, c);
    expect(all_attached, "add_component attaches every renderer-side component");
    expect(go->components.size() == 1 + added.size(), "GameObject lists the Transform and all 7 components");

    // GetComponent<SpriteRenderer> walks go->components (player::get_component).
    Component* found = nullptr;
    for (Component* c : go->components)
        if (c->class_id == ClassID::SpriteRenderer) found = c;
    expect(found == sr, "the SpriteRenderer is found in go->components");

    // Instantiate clones every listed component onto the clone (without a managed runtime the renderer-side ones
    // clone as placeholders: the count is what shows they were listed).
    auto* clone = dynamic_cast<GameObject*>(player::instantiate(go));
    expect(clone != nullptr, "Instantiate(go) returns a GameObject");
    if (clone) {
        expect(clone->components.size() == go->components.size(), "Instantiate clones every component");
        bool owned = true;
        for (Component* c : clone->components) owned = owned && c && c->game_object == clone;
        expect(owned, "every cloned component belongs to the clone");
        player::destroy_immediate(clone);
        expect(clone->is_destroyed(), "Destroy(clone) destroys the clone");
    }

    // Destroying one component unlinks it from its GameObject (each on_retire override reaches the base).
    for (Component* c : added) {
        player::destroy_immediate(c);
        char what[96];
        std::snprintf(what, sizeof(what), "Destroy(%s) removes it from go->components", class_id_name(c->class_id));
        expect(c->is_destroyed() && !has_component(go, c) && c->game_object == nullptr, what);
    }
    expect(go->components.size() == 1, "only the Transform is left");
    flush_graveyard();  // frees the components; go->components must hold no pointer to them
    expect(go->components.size() == 1 && go->transform() != nullptr, "the GameObject survives the flush intact");

    // Destroy(go) retires the GameObject and every component it lists.
    auto* sr2 = new SpriteRenderer();
    auto* mf2 = new MeshFilter();
    go->add_component(sr2);
    go->add_component(mf2);
    player::destroy_immediate(go);
    expect(go->is_destroyed() && sr2->is_destroyed() && mf2->is_destroyed(),
           "Destroy(go) destroys its SpriteRenderer and MeshFilter");
    flush_graveyard();

    // Destroying a component through the graveyard path directly (retire_object) also unlinks it.
    auto* go3 = make_go("Direct");
    auto* sm3 = new SpriteMask();
    go3->add_component(sm3);
    retire_object(sm3);
    expect(!has_component(go3, sm3), "retire_object(SpriteMask) unlinks it");
    retire_object(go3);
    flush_graveyard();
}

// Default materials and textures are recreated after they retire instead of dangling.
void test_defaults_survive_retirement() {
    using namespace radical;
    using namespace radical::render;
    Texture2D* white = white_texture();
    expect(white && !white->is_destroyed(), "white_texture() exists");
    retire_object(white);
    flush_graveyard();
    Texture2D* white2 = white_texture();
    expect(white2 && !white2->is_destroyed(), "white_texture() is recreated after it retires");
    Texture2D* black = black_texture();
    retire_object(black);
    flush_graveyard();
    expect(black_texture() && !black_texture()->is_destroyed(), "black_texture() is recreated after it retires");
    Material* sprite_mat = default_sprite_material();
    expect(sprite_mat && !sprite_mat->is_destroyed(), "default_sprite_material() exists");
    retire_object(sprite_mat);
    flush_graveyard();
    Material* sprite_mat2 = default_sprite_material();
    expect(sprite_mat2 && !sprite_mat2->is_destroyed(), "default_sprite_material() is recreated after it retires");
}

void test_mesh_and_canvas_renderer_reuse() {
    using namespace radical;
    using namespace radical::render;

    auto* go = new GameObject();
    go->name = "ReuseUI";
    auto* cr = new CanvasRenderer();
    go->add_component(cr);

    auto* m = new Mesh();
    const float v_a[12] = {0, 0, 0, 0, 10, 0, 10, 10, 0, 10, 0, 0};
    const float v_b[12] = {1, 2, 0, 1, 12, 0, 11, 12, 0, 11, 2, 0};
    const float v_c[12] = {2, 4, 0, 2, 14, 0, 12, 14, 0, 12, 4, 0};
    const uint32_t i_a[6] = {0, 1, 2, 0, 2, 3};
    const uint32_t i_b[6] = {0, 2, 3, 0, 1, 2};

    m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(v_a), 4);
    m->set_indices(0, 0, i_a, 6, false, 0);
    const uint64_t rev0 = m->revision();

    // 1. Byte-identical channel and index writes preserve revision.
    m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(v_a), 4);
    m->set_indices(0, 0, i_a, 6, false, 0);
    expect(m->revision() == rev0, "Mesh: byte-identical set_channel/set_indices do not bump revision");

    // 2. First mutation switches to an uninterned blob; second same-size mutation overwrites in place.
    m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(v_b), 4);
    const MeshBlob* pos_blob_1 = m->channel(0);
    const uint64_t rev1 = m->revision();
    expect(pos_blob_1 && !(pos_blob_1->flags & MeshBlob::kInterned) && rev1 != rev0,
           "Mesh: mutating an existing channel produces an uninterned blob and bumps revision");

    m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(v_c), 4);
    const MeshBlob* pos_blob_2 = m->channel(0);
    expect(pos_blob_2 == pos_blob_1 && m->revision() != rev1,
           "Mesh: repeated same-size set_channel overwrites the uninterned blob in place");
    std::vector<uint8_t> readback;
    expect(m->get_channel(0, gfx::AttribFormat::Float32, 3, readback) &&
               readback.size() == sizeof(v_c) && std::memcmp(readback.data(), v_c, sizeof(v_c)) == 0,
           "Mesh: in-place overwritten channel reads back exact bytes");

    m->set_indices(0, 0, i_b, 6, false, 0);
    const MeshBlob* idx_blob_1 = m->indices(0);
    m->set_indices(0, 0, i_a, 6, false, 0);
    const MeshBlob* idx_blob_2 = m->indices(0);
    expect(idx_blob_1 && !(idx_blob_1->flags & MeshBlob::kInterned) && idx_blob_2 == idx_blob_1,
           "Mesh: repeated same-size set_indices overwrites the uninterned index blob in place");

    // 3. CanvasRenderer::set_mesh skips unchanged revision and skips byte-identical rebuilt meshes.
    cr->set_mesh(m);
    expect(cr->data() != nullptr, "CanvasRenderer::set_mesh allocates Data");
    const uint64_t mv0 = cr->data()->mesh_version;
    const uint8_t* ch0_buf = cr->data()->mesh_data.channels[0].data.data();

    cr->set_mesh(m);
    expect(cr->data()->mesh_version == mv0,
           "CanvasRenderer::set_mesh with same Mesh and revision does not bump mesh_version");

    // Simulate Graphic.workerMesh: clear and refill with byte-identical vertices/indices.
    m->clear(false);
    m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(v_c), 4);
    m->set_indices(0, 0, i_a, 6, false, 0);
    expect(m->channel(0) && !(m->channel(0)->flags & MeshBlob::kInterned),
           "Mesh: after clear(), new channels stay uninterned");
    cr->set_mesh(m);
    expect(cr->data()->mesh_version == mv0 && cr->data()->mesh_data.channels[0].data.data() == ch0_buf,
           "CanvasRenderer::set_mesh with byte-identical rebuilt mesh keeps mesh_version and buffer capacity");

    // 4. Actual geometry change bumps mesh_version while reusing channel buffer capacity.
    m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(v_a), 4);
    cr->set_mesh(m);
    const uint64_t mv1 = cr->data()->mesh_version;
    expect(mv1 != mv0 && cr->data()->mesh_data.channels[0].data.data() == ch0_buf &&
               std::memcmp(cr->data()->mesh_data.channels[0].data.data(), v_a, sizeof(v_a)) == 0,
           "CanvasRenderer::set_mesh updates changed bytes in place without reallocating channel buffer");

    // 5. Repeated SetMesh(nullptr) bumps mesh_version only when clearing non-empty mesh data.
    cr->set_mesh(nullptr);
    const uint64_t mv2 = cr->data()->mesh_version;
    expect(mv2 != mv1 && cr->data()->mesh_data.empty(), "CanvasRenderer::set_mesh(nullptr) clears mesh and bumps version");
    cr->set_mesh(nullptr);
    expect(cr->data()->mesh_version == mv2, "CanvasRenderer::set_mesh(nullptr) on empty renderer is a no-op");

    // 6. CanvasRenderer::mesh_all_alpha_zero tracks 4-component vertex COLOR channels (UNorm8 and Float32).
    m->clear(false);
    m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(v_a), 4);
    m->set_indices(0, 0, i_a, 6, false, 0);
    cr->set_mesh(m);
    expect(!cr->mesh_all_alpha_zero, "CanvasMesh without COLOR channel is not all_alpha_zero");

    const uint8_t c_zero8[16] = {255, 128, 64, 0, 255, 255, 255, 0, 0, 0, 0, 0, 10, 20, 30, 0};
    m->set_channel(3, gfx::AttribFormat::UNorm8, 4, c_zero8, 4);
    cr->set_mesh(m);
    expect(cr->mesh_all_alpha_zero, "CanvasMesh with UNorm8 all-zero alpha sets mesh_all_alpha_zero");

    uint8_t c_one8[16];
    std::memcpy(c_one8, c_zero8, sizeof(c_one8));
    c_one8[11] = 1;
    m->set_channel(3, gfx::AttribFormat::UNorm8, 4, c_one8, 4);
    cr->set_mesh(m);
    expect(!cr->mesh_all_alpha_zero, "CanvasMesh with any non-zero UNorm8 alpha clears mesh_all_alpha_zero");

    const float c_zerof[16] = {1, 1, 1, 0, 1, 1, 1, 0, 1, 1, 1, 0, 1, 1, 1, 0};
    m->set_channel(3, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(c_zerof), 4);
    cr->set_mesh(m);
    expect(cr->mesh_all_alpha_zero, "CanvasMesh with Float32 all-zero alpha sets mesh_all_alpha_zero");

    float c_onef[16];
    std::memcpy(c_onef, c_zerof, sizeof(c_onef));
    c_onef[7] = 0.25f;
    m->set_channel(3, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(c_onef), 4);
    cr->set_mesh(m);
    expect(!cr->mesh_all_alpha_zero, "CanvasMesh with any positive Float32 alpha clears mesh_all_alpha_zero");

    m->set_channel(3, gfx::AttribFormat::UNorm8, 4, c_zero8, 4);
    cr->set_mesh(m);
    expect(cr->mesh_all_alpha_zero, "CanvasMesh re-sets mesh_all_alpha_zero when fading back to 0");
    cr->set_mesh(nullptr);
    expect(!cr->mesh_all_alpha_zero, "CanvasRenderer::set_mesh(nullptr) resets mesh_all_alpha_zero");

    retire_object(m);
    retire_object(go);
    flush_graveyard();
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_alpha8_and_r8_formats();
    test_rect_transform_local_position();
    test_rect_contains_screen_point_tilted_under_scale();
    test_mesh_submesh_and_bounds();
    test_canvas_renderer_and_sprite_lifecycle();
    test_renderer_components_lifetime();
    test_defaults_survive_retirement();
    test_mesh_and_canvas_renderer_reuse();
    if (g_failures > 0) {
        std::fprintf(stderr, "%d test(s) failed\n", g_failures);
        return 1;
    }
    std::printf("ugui_sprite_test: all checks passed\n");
    return 0;
}
