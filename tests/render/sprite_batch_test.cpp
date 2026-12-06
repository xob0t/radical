// Unit tests for the CPU-transform SpriteRenderer dynamic batcher (runtime/render/sprite.cpp):
// - matching sprites share the same SpriteBatchKey;
// - main/alpha texture changes produce distinct batch keys (breaking a batch);
// - SpriteMask interaction (VisibleInsideMask / VisibleOutsideMask) rejects batching (ok == false);
// - non-axis-aligned transforms and non-empty MaterialPropertyBlocks reject batching;
// - single-axis flip (flipX XOR flipY) swaps triangle winding indices (i0, i2, i1) and negates the flipped axis,
//   while dual-axis flip (flipX && flipY) keeps the original winding and negates both axes.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

#include "core/object.h"
#include "render/material.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "test_assert.h"

namespace {

using namespace radical;
using namespace radical::render;
using radical::test::expect;
using radical::test::expect_eq;
using radical::test::expect_near;

Sprite* make_quad_sprite(Texture2D* tex, Texture2D* alpha_tex = nullptr) {
    auto* sp = new Sprite();
    sp->texture = tex;
    sp->alpha_texture = alpha_tex;
    sp->positions = {
        {-1.0f, -2.0f, 0.0f},
        { 1.0f, -2.0f, 0.0f},
        { 1.0f,  2.0f, 0.0f},
        {-1.0f,  2.0f, 0.0f},
    };
    sp->uvs = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    sp->indices = {0, 1, 2, 0, 2, 3};
    return sp;
}

SpriteRenderer* make_sprite_renderer(GameObject* go, Sprite* sp, Material* mat) {
    auto* sr = new SpriteRenderer();
    go->add_component(sr);
    sr->sprite = sp;
    sr->set_shared_material(0, mat);
    sr->enabled = true;
    return sr;
}

bool keys_match(const SpriteBatchKey& a, const SpriteBatchKey& b) {
    return a.ok && b.ok && a.mat == b.mat && a.main_tex == b.main_tex && a.alpha_tex == b.alpha_tex;
}

}  // namespace

int main() {
    auto* tex_a = new Texture2D();
    auto* tex_b = new Texture2D();
    auto* alpha_a = new Texture2D();

    auto* shader = new Shader();
    shader->data = std::make_shared<ShaderData>();
    auto* mat_a = new Material();
    mat_a->shader = shader;
    auto* mat_b = new Material();
    mat_b->shader = shader;

    auto* sp_a1 = make_quad_sprite(tex_a);
    auto* sp_a2 = make_quad_sprite(tex_a);
    auto* sp_b = make_quad_sprite(tex_b);
    auto* sp_alpha = make_quad_sprite(tex_a, alpha_a);

    auto* go1 = new GameObject();
    auto* go2 = new GameObject();
    auto* sr1 = make_sprite_renderer(go1, sp_a1, mat_a);
    auto* sr2 = make_sprite_renderer(go2, sp_a2, mat_a);

    const Matrix4 id = Matrix4::identity();

    // 1. Compatible consecutive sprites produce matching batch keys.
    {
        const SpriteBatchKey k1 = sprite_batch_key(sr1, id);
        const SpriteBatchKey k2 = sprite_batch_key(sr2, id);
        expect(k1.ok && k2.ok, "compatible plain sprites are batchable");
        expect(keys_match(k1, k2), "same material and texture share the same SpriteBatchKey");
    }

    // 2. Break on texture change (main_tex and alpha_tex) and material change.
    {
        sr2->sprite = sp_b;
        const SpriteBatchKey k1 = sprite_batch_key(sr1, id);
        const SpriteBatchKey k2 = sprite_batch_key(sr2, id);
        expect(k1.ok && k2.ok && k1.main_tex == tex_a && k2.main_tex == tex_b,
               "different main texture resolves distinct main_tex pointers");
        expect(!keys_match(k1, k2), "batch breaks on main texture change");

        sr2->sprite = sp_alpha;
        const SpriteBatchKey k_alpha = sprite_batch_key(sr2, id);
        expect(k_alpha.ok && k_alpha.alpha_tex == alpha_a && !keys_match(k1, k_alpha),
               "batch breaks on external alpha texture change");

        sr2->sprite = sp_a2;
        sr2->set_shared_material(0, mat_b);
        const SpriteBatchKey k_mat = sprite_batch_key(sr2, id);
        expect(k_mat.ok && !keys_match(k1, k_mat), "batch breaks on material change");
        sr2->set_shared_material(0, mat_a);
    }

    // 3. Break on SpriteMask interaction (VisibleInsideMask = 1, VisibleOutsideMask = 2).
    {
        sr2->mask_interaction = 1;
        expect(!sprite_batch_key(sr2, id).ok, "VisibleInsideMask (mask_interaction=1) breaks sprite batching");
        sr2->mask_interaction = 2;
        expect(!sprite_batch_key(sr2, id).ok, "VisibleOutsideMask (mask_interaction=2) breaks sprite batching");
        sr2->mask_interaction = 0;
        expect(sprite_batch_key(sr2, id).ok, "mask_interaction=0 restores batchability");
    }

    // 4. Non-axis-aligned transform and non-empty MaterialPropertyBlock break batching.
    {
        Matrix4 rot = Matrix4::identity();
        rot.at(0, 0) = 0.0f;
        rot.at(0, 1) = -1.0f;
        rot.at(1, 0) = 1.0f;
        rot.at(1, 1) = 0.0f;
        expect(!sprite_batch_key(sr2, rot).ok, "rotated matrix rejects CPU-exact sprite batching");

        sr2->edit_property_block().set_float(property_id("_Custom"), 1.0f);
        expect(!sprite_batch_key(sr2, id).ok, "non-empty MaterialPropertyBlock rejects sprite batching");
        sr2->clear_property_block();
        expect(sprite_batch_key(sr2, id).ok, "cleared MaterialPropertyBlock restores batchability");
    }

    // 5. Index swap for single-axis flip (flipX XOR flipY) and vertex transform / base offset accumulation.
    {
        std::vector<Vector3> pos;
        std::vector<Vector2> uv;
        std::vector<Color> col;
        std::vector<uint16_t> idx;

        Matrix4 xform = Matrix4::identity();
        xform.at(0, 0) = 2.0f;
        xform.at(1, 1) = 3.0f;
        xform.at(0, 3) = 10.0f;
        xform.at(1, 3) = 20.0f;

        // Sprite 0: unflipped (base = 0) -> winding preserved (0, 1, 2, 0, 2, 3).
        sr1->flip_x = false;
        sr1->flip_y = false;
        expect(append_sprite_to_batch(sr1, xform, pos, uv, col, idx), "append unflipped sprite succeeds");
        expect_eq(pos.size(), size_t(4), "unflipped sprite appends 4 vertices");
        expect_near(pos[0].x, 8.0f, 1e-6f, "unflipped v0.x = -1 * 2 + 10 = 8");
        expect_near(pos[0].y, 14.0f, 1e-6f, "unflipped v0.y = -2 * 3 + 20 = 14");
        const std::vector<uint16_t> want_unflipped = {0, 1, 2, 0, 2, 3};
        expect(idx == want_unflipped, "unflipped sprite keeps original triangle winding (0,1,2, 0,2,3)");

        // Sprite 1: flipX only (base = 4) -> X negated AND winding swapped (4,6,5, 4,7,6).
        sr1->flip_x = true;
        sr1->flip_y = false;
        expect(append_sprite_to_batch(sr1, xform, pos, uv, col, idx), "append flipX sprite succeeds");
        expect_near(pos[4].x, 12.0f, 1e-6f, "flipX v0.x = +1 * 2 + 10 = 12");
        expect_near(pos[4].y, 14.0f, 1e-6f, "flipX v0.y unchanged = 14");
        const std::vector<uint16_t> got_fx(idx.begin() + 6, idx.begin() + 12);
        const std::vector<uint16_t> want_fx = {4, 6, 5, 4, 7, 6};
        expect(got_fx == want_fx, "single-axis flipX swaps triangle winding (i0, i2, i1)");

        // Sprite 2: flipY only (base = 8) -> Y negated AND winding swapped (8,10,9, 8,11,10).
        sr1->flip_x = false;
        sr1->flip_y = true;
        expect(append_sprite_to_batch(sr1, xform, pos, uv, col, idx), "append flipY sprite succeeds");
        expect_near(pos[8].x, 8.0f, 1e-6f, "flipY v0.x unchanged = 8");
        expect_near(pos[8].y, 26.0f, 1e-6f, "flipY v0.y = +2 * 3 + 20 = 26");
        const std::vector<uint16_t> got_fy(idx.begin() + 12, idx.begin() + 18);
        const std::vector<uint16_t> want_fy = {8, 10, 9, 8, 11, 10};
        expect(got_fy == want_fy, "single-axis flipY swaps triangle winding (i0, i2, i1)");

        // Sprite 3: both flipX && flipY (base = 12) -> both negated, winding NOT swapped (12,13,14, 12,14,15).
        sr1->flip_x = true;
        sr1->flip_y = true;
        expect(append_sprite_to_batch(sr1, xform, pos, uv, col, idx), "append flipX+flipY sprite succeeds");
        expect_near(pos[12].x, 12.0f, 1e-6f, "flipX+flipY v0.x = 12");
        expect_near(pos[12].y, 26.0f, 1e-6f, "flipX+flipY v0.y = 26");
        const std::vector<uint16_t> got_fxy(idx.begin() + 18, idx.begin() + 24);
        const std::vector<uint16_t> want_fxy = {12, 13, 14, 12, 14, 15};
        expect(got_fxy == want_fxy, "dual-axis flipX+flipY preserves triangle winding (i0, i1, i2)");
    }

    return radical::test::summary("sprite_batch");
}
