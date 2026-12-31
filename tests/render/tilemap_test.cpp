// Grid cell geometry, Tilemap cells, assets and animation, and the TilemapRenderer's chunk cache
// (render/tilemap.h).
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "core/object.h"
#include "gfx/device.h"
#include "player/player.h"
#include "render/material.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "render/tilemap.h"
#include "render/visibility.h"
#include "test_runner.h"

namespace {

using namespace radical;
using namespace radical::render;

int g_failures = 0;

void expect(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        g_failures++;
    }
}

bool near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }
bool near3(const Vector3& a, const Vector3& b) { return near(a.x, b.x) && near(a.y, b.y) && near(a.z, b.z); }

Sprite* unit_sprite() {
    auto* sp = new Sprite();
    sp->rect = {0, 0, 16, 16};
    sp->pixels_per_unit = 16;
    sp->build_fallback_quad();
    return sp;
}

void test_rectangle_layout() {
    GridGeometry g;
    g.cell_size = {2, 1, 0};
    g.cell_gap = {0.5f, 0, 0};
    expect(near3(g.cell_to_local_interpolated({3, -2, 0}), {7.5f, -2, 0}), "rectangle: cell * (size + gap)");
    const Vector3Int c = g.local_to_cell({7.6f, -1.5f, 0});
    expect(c.x == 3 && c.y == -2 && c.z == 0, "rectangle: local_to_cell floors");
    const Vector3Int n = g.local_to_cell({-0.1f, -0.1f, 0});
    expect(n.x == -1 && n.y == -1, "rectangle: negative coordinates floor down");
    g.swizzle = 1;  // XZY
    expect(near3(g.cell_to_local_interpolated({1, 2, 0}), {2.5f, 0, 2}), "XZY swizzle moves y to z");
    expect(near3(g.local_to_cell_interpolated({2.5f, 0, 2}), {1, 2, 0}), "XZY swizzle round-trips");
}

void test_isometric_and_hexagon_layouts() {
    GridGeometry iso;
    iso.layout = int32_t(CellLayout::Isometric);
    iso.cell_size = {1, 0.5f, 1};
    expect(near3(iso.cell_to_local_interpolated({1, 0, 0}), {0.5f, 0.25f, 0}), "isometric: +x goes right and up");
    expect(near3(iso.cell_to_local_interpolated({0, 1, 0}), {-0.5f, 0.25f, 0}), "isometric: +y goes left and up");
    const Vector3 back = iso.local_to_cell_interpolated(iso.cell_to_local_interpolated({2.25f, -1.5f, 0}));
    expect(near3(back, {2.25f, -1.5f, 0}), "isometric: local_to_cell_interpolated inverts cell_to_local");
    const Vector3Int ic = iso.local_to_cell({0.1f, 0.3f, 0});
    expect(ic.x == 0 && ic.y == 0, "isometric: a point in the diamond above the origin is cell (0, 0)");

    GridGeometry hex;  // Point Top
    hex.layout = int32_t(CellLayout::Hexagon);
    expect(near3(hex.cell_to_local_interpolated({0, 1, 0}), {0.5f, 0.75f, 0}), "point top: odd rows shift half a cell");
    expect(near3(hex.cell_to_local_interpolated({0, -1, 0}), {0.5f, -0.75f, 0}), "point top: negative odd rows too");
    Vector3Int c = hex.local_to_cell({2.45f, 0.8f, 0});
    expect(c.x == 2 && c.y == 1, "point top: local_to_cell picks the nearest center");
    // Below the zigzag between rows 0 and 1: nearer (1, 0)'s center than (1, 1)'s, which rounding the row first misses.
    c = hex.local_to_cell({1.0f, 0.4f, 0});
    expect(c.x == 1 && c.y == 0, "point top: picking along the zigzag edge");
    for (int y = -2; y <= 2; y++)
        for (int x = -2; x <= 2; x++) {
            const Vector3 p = hex.cell_to_local_interpolated({float(x), float(y), 0});
            const Vector3Int q = hex.local_to_cell(p);
            expect(q.x == x && q.y == y, "point top: every center picks its own cell");
        }

    GridGeometry flat = hex;  // Flat Top: the Point Top layout with the YXZ swizzle
    flat.swizzle = 2;
    expect(near3(flat.cell_to_local_interpolated({0, 1, 0}), {0.75f, 0.5f, 0}),
           "flat top: +y moves 3/4 of a cell across, odd columns shift up half a cell");
    for (int y = -2; y <= 2; y++)
        for (int x = -2; x <= 2; x++) {
            const Vector3Int q = flat.local_to_cell(flat.cell_to_local_interpolated({float(x), float(y), 0}));
            expect(q.x == x && q.y == y, "flat top: every center picks its own cell");
        }
}

struct Scene {
    GameObject* go = nullptr;
    Tilemap* tm = nullptr;
    TilemapRenderer* r = nullptr;
    Sprite* sp = nullptr;
};

// A 16x16-cell tilemap of 1x1 sprites in 4x4-cell chunks.
Scene make_scene() {
    Scene s;
    s.go = new GameObject();
    s.go->add_component(new Transform());
    s.tm = new Tilemap();
    s.tm->matrices.push_back(Matrix4::identity());
    s.tm->colors.push_back({1, 1, 1, 1});
    s.go->add_component(s.tm);
    s.r = new TilemapRenderer();
    s.r->chunk_size = {4, 4, 1};
    s.go->add_component(s.r);
    s.sp = unit_sprite();
    s.tm->sprites.push_back(s.sp);
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 16; x++) s.tm->cell({x, y, 0}).sprite = 0;
    return s;
}

void free_scene(Scene& s) {
    retire_object(s.go);
    retire_object(s.sp);
}

// A view of [x0, x0 + 7.5] x [y0, y0 + 7.5] in the tilemap's local space: 2x2 chunks of 4x4 one-unit cells.
Matrix4 view(float x0, float y0) { return Matrix4::ortho(x0, x0 + 7.5f, y0, y0 + 7.5f, -10, 10); }

void test_chunk_cache() {
    Scene s = make_scene();
    size_t n = tilemap_prepare_view(s.r, view(0, 0), 1, true);
    TilemapCacheStats st = tilemap_cache_stats(s.r);
    expect(st.chunks == 16, "16 chunks of cells");
    expect(n == 4 && st.built == 4 && st.builds == 4, "only the 4 chunks in view are built");

    // One cell edit rebuilds only its own chunk.
    Tilemap::Tile* t = s.tm->find({1, 1, 0});
    t->color = s.tm->add_color({1, 0, 0, 1});
    s.tm->touch_cell({1, 1, 0});
    tilemap_prepare_view(s.r, view(0, 0), 2, true);
    expect(tilemap_cache_stats(s.r).builds == 5, "an edit in view rebuilds one chunk");

    // An edit out of view builds nothing until the chunk comes into view.
    s.tm->find({13, 13, 0})->color = s.tm->add_color({0, 1, 0, 1});
    s.tm->touch_cell({13, 13, 0});
    tilemap_prepare_view(s.r, view(0, 0), 3, true);
    expect(tilemap_cache_stats(s.r).builds == 5 && tilemap_cache_stats(s.r).built == 4, "an edit out of view builds nothing");

    // Removing and adding cells moves them between chunks without touching the others.
    s.tm->remove({2, 2, 0});
    s.tm->cell({20, 20, 0}).sprite = 0;
    tilemap_prepare_view(s.r, view(0, 0), 4, true);
    st = tilemap_cache_stats(s.r);
    expect(st.builds == 6 && st.chunks == 17, "a removed cell rebuilds its chunk; an added one makes a chunk");

    // Animated tiles: only chunks in view follow their frames.
    Sprite* other = unit_sprite();
    Tilemap::CellData d;
    d.sprite = s.sp;
    d.animated = true;
    d.anim.sprites = {s.sp, other};
    d.anim.speed = 1;
    s.tm->set_cell({13, 13, 0}, nullptr, d);  // out of view
    player::state.time = 0;
    tilemap_prepare_view(s.r, view(0, 0), 5, true);
    const uint64_t before = tilemap_cache_stats(s.r).builds;
    player::state.time = 1;  // the next frame of the animation
    tilemap_prepare_view(s.r, view(0, 0), 6, true);
    expect(tilemap_cache_stats(s.r).builds == before, "an animated chunk out of view isn't rebuilt");
    s.tm->set_cell({3, 3, 0}, nullptr, d);  // in view
    tilemap_prepare_view(s.r, view(0, 0), 7, true);
    const uint64_t b2 = tilemap_cache_stats(s.r).builds;
    player::state.time = 2;
    tilemap_prepare_view(s.r, view(0, 0), 8, true);
    expect(tilemap_cache_stats(s.r).builds == b2 + 1, "an animated chunk in view is rebuilt when its frame changes");
    tilemap_prepare_view(s.r, view(0, 0), 9, true);
    expect(tilemap_cache_stats(s.r).builds == b2 + 1, "and not again while the frame stays");
    player::state.time = 0;

    // maxChunkCount / maxFrameAge: chunks unused for longer than the age go once more than the count are built.
    s.r->max_chunk_count = 4;
    s.r->max_frame_age = 2;
    tilemap_prepare_view(s.r, view(8.5f, 8.5f), 10, true);
    expect(tilemap_cache_stats(s.r).built == 8, "a new view builds its chunks; the old ones are still young");
    tilemap_prepare_view(s.r, view(8.5f, 8.5f), 14, true);
    expect(tilemap_cache_stats(s.r).built == 4, "chunks unused past maxFrameAge go down to maxChunkCount");

    retire_object(other);
    free_scene(s);
}

void test_grid_changes_rebuild() {
    Scene s = make_scene();
    tilemap_prepare_view(s.r, view(0, 0), 1, true);
    const TilemapCacheStats a = tilemap_cache_stats(s.r);
    auto* grid = new Grid();
    grid->cell_size = {2, 2, 0};
    s.go->add_component(grid);  // the tilemap's layout grid (on its own object)
    tilemap_prepare_view(s.r, view(0, 0), 2, true);
    const TilemapCacheStats b = tilemap_cache_stats(s.r);
    expect(b.visible == 1 && b.builds == a.builds + 1, "a new cell size rebuilds: twice the cells, one chunk in view");
    grid->cell_gap = {1, 1, 0};
    tilemap_prepare_view(s.r, view(0, 0), 3, true);
    expect(tilemap_cache_stats(s.r).builds == b.builds + 1, "a cell gap change rebuilds");
    grid->cell_layout = int32_t(CellLayout::Isometric);
    tilemap_prepare_view(s.r, view(0, 0), 4, true);
    expect(tilemap_cache_stats(s.r).builds > b.builds + 1, "a layout change rebuilds");
    free_scene(s);
}

void test_individual_order() {
    Scene s = make_scene();
    s.r->mode = 1;
    s.r->sort_order = 3;  // TopRight
    tilemap_prepare_view(s.r, view(0, 0), 1, false);
    std::vector<Vector3Int> cells;
    tilemap_visible_cells(s.r, cells);
    expect(cells.size() == 64, "the 64 cells of the 4 chunks in view");
    expect(cells.size() >= 2 && cells[0].x == 7 && cells[0].y == 7 && cells[1].x == 6 && cells[1].y == 7,
           "TopRight: the top row first, right to left");
    s.r->sort_order = 0;  // BottomLeft
    tilemap_prepare_view(s.r, view(0, 0), 2, false);
    tilemap_visible_cells(s.r, cells);
    expect(!cells.empty() && cells[0].x == 0 && cells[0].y == 0 && cells[1].x == 1 && cells[1].y == 0,
           "BottomLeft: the bottom row first, left to right");
    free_scene(s);
}

void test_cells_assets_and_bounds() {
    auto* tm = new Tilemap();
    tm->matrices.push_back(Matrix4::identity());
    tm->colors.push_back({1, 1, 1, 1});
    const uint64_t v0 = tm->version;
    Tilemap::Tile& a = tm->cell({1, 2, 0});
    expect(tm->version != v0, "adding a cell bumps the version");
    expect(a.sprite == Tilemap::kNone, "a new cell has no sprite");
    tm->cell({-4, 5, 0});
    tm->cell({3, -1, 0});
    expect(tm->find({-4, 5, 0}) != nullptr && tm->find({0, 0, 0}) == nullptr, "find by position");
    expect(Tilemap::key({-1, 0, 0}) != Tilemap::key({0, -1, 0}), "keys of negative cells differ");
    tm->remove({1, 2, 0});
    expect(tm->tiles.size() == 2 && !tm->find({1, 2, 0}), "remove drops the cell");
    expect(tm->find({3, -1, 0}) && tm->find({3, -1, 0})->pos.x == 3, "remove keeps the index of the moved cell");
    tm->compress_bounds();
    expect(tm->origin.x == -4 && tm->origin.y == -1 && tm->size.x == 8 && tm->size.y == 7 && tm->size.z == 1,
           "compress_bounds covers every cell");

    // ResizeBounds applies the origin and size the caller set.
    tm->origin = {0, -1, 0};
    tm->size = {4, 1, 1};
    tm->resize_bounds();
    expect(tm->tiles.size() == 1 && tm->find({3, -1, 0}) && !tm->find({-4, 5, 0}), "resize_bounds drops cells outside");

    // A destroyed tile asset resolves to null, not a dangling pointer.
    auto* asset = new Texture2D();
    tm->set_cell({0, 0, 0}, asset, Tilemap::CellData{});
    expect(tm->asset_of(*tm->find({0, 0, 0})) == asset, "the cell's asset");
    retire_object(asset);
    expect(tm->asset_of(*tm->find({0, 0, 0})) == nullptr, "a destroyed asset is gone from the cell");

    // A new asset replaces everything the cell showed.
    Sprite* s1 = unit_sprite();
    Sprite* s2 = unit_sprite();
    Tilemap::CellData old;
    old.sprite = s1;
    old.color = {1, 0, 0, 1};
    old.matrix = Matrix4::scale(2, 2, 1);
    old.flags = 3;
    old.animated = true;
    old.anim.sprites = {s1, s2};
    tm->set_cell({0, 0, 0}, nullptr, old);
    Tilemap::Tile* t = tm->find({0, 0, 0});
    tm->set_animation_frame(*t, 1);
    Tilemap::CellData plain;
    plain.sprite = s2;
    tm->set_cell({0, 0, 0}, nullptr, plain);
    t = tm->find({0, 0, 0});
    expect(tm->current_sprite(*t) == s2 && t->anim == Tilemap::kNone, "the new sprite, no animation");
    expect(tm->colors[t->color].g == 1 && tm->matrices[t->matrix].at(0, 0) == 1 && t->flags == 0 &&
               t->anim_time_shift == 0,
           "white, identity, no flags, the animation clock reset");
    retire_object(tm);
    retire_object(s1);
    retire_object(s2);

    // Bounds and the tile anchor: GetCellCenterLocal is CellToLocalInterpolated(cell) + (anchor).
    auto* go = new GameObject();
    go->add_component(new Transform());
    auto* bm = new Tilemap();
    bm->matrices.push_back(Matrix4::identity());
    bm->colors.push_back({1, 1, 1, 1});
    go->add_component(bm);
    Sprite* sp = unit_sprite();
    bm->sprites.push_back(sp);
    bm->cell({0, 0, 0}).sprite = 0;
    bm->cell({3, 1, 0}).sprite = 0;
    Vector3 c, e;
    expect(bm->local_bounds(c, e), "a tilemap with sprites has bounds");
    expect(near3(c, {2, 1, 0}) && near3(e, {2, 1, 0}), "bounds span both 1x1 tiles centered on their cells");
    bm->tile_anchor = {0, 0, 0};
    bm->local_bounds(c, e);
    expect(near3(c, {1.5f, 0.5f, 0}), "the tile anchor moves the sprites");
    auto* hex = new Grid();
    hex->cell_layout = int32_t(CellLayout::Hexagon);
    go->add_component(hex);
    bm->tile_anchor = {0.5f, 0.5f, 0};
    GridGeometry g = bm->geometry();
    const Vector3 want = {g.cell_to_local_interpolated({1, 1, 0}).x + g.cell_to_local_interpolated({0.5f, 0.5f, 0}).x,
                          g.cell_to_local_interpolated({1, 1, 0}).y + g.cell_to_local_interpolated({0.5f, 0.5f, 0}).y, 0};
    expect(near3(bm->cell_center_local({1, 1, 0}), want), "hexagon: cell center = cell position + anchor offset");
    retire_object(go);
    retire_object(sp);
}

void test_animation_frames() {
    auto* tm = new Tilemap();
    tm->matrices.push_back(Matrix4::identity());
    tm->colors.push_back({1, 1, 1, 1});
    Sprite* s0 = unit_sprite();
    Sprite* s1 = unit_sprite();
    Sprite* s2 = unit_sprite();
    Tilemap::Anim an;
    an.sprites = {s0, s1, s2};
    an.speed = 2;
    an.time_offset = 0.25f;
    tm->anims.push_back(an);
    tm->animation_frame_rate = 2;  // 4 frames a second
    Tilemap::Tile& t = tm->cell({0, 0, 0});
    t.anim = 0;
    player::state.time = 0;
    expect(tm->current_frame(t) == 1, "time offset 0.25 s at 4 fps starts on frame 1");
    player::state.time = 0.5;
    expect(tm->current_frame(t) == 0, "frames wrap: (0.75 s * 4) mod 3");
    expect(tm->current_sprite(t) == s0, "the current sprite follows the frame");

    // SetAnimationFrame moves the clock to that frame; playback continues from there.
    player::state.time = 10;
    tm->set_animation_frame(t, 2);
    expect(tm->current_frame(t) == 2, "SetAnimationFrame shows the frame");
    player::state.time = 10.25;
    expect(tm->current_frame(t) == 0, "a frame later the animation has moved on (wrapping)");
    player::state.time = 10.5;
    expect(tm->current_frame(t) == 1, "and keeps playing");
    tm->set_animation_time(t, 0.5);
    expect(near(float(tm->animation_time(t)), 0.5f) && tm->current_frame(t) == 2, "SetAnimationTime sets the clock");

    tm->anims[0].flags = 1;  // LoopOnce
    t.anim_time_shift = 0;
    player::state.time = 10;
    expect(tm->current_frame(t) == 2, "LoopOnce holds the last frame");
    tm->anims[0].flags = 2;  // PauseAnimation: the clock stands at its start time
    expect(tm->current_frame(t) == 1, "PauseAnimation holds the frame of its start time");
    player::state.time = 0;
    retire_object(tm);
    for (Sprite* s : {s0, s1, s2}) retire_object(s);
}

// Models GxmDevice's buffer lifetimes: update_buffer copies into a per-frame transient ring whose contents are
// clobbered on present(), whereas create_buffer and write_buffer use persistent per-buffer memory.
class TransientRingTestDevice final : public gfx::Device {
public:
    struct TestBuffer final : public gfx::Buffer {
        std::vector<uint8_t> persistent;
        uint8_t* base = nullptr;
    };
    struct CapturedDraw {
        uint32_t stride = 0;
        uint32_t index_count = 0;
        std::vector<uint8_t> vertices;
        std::vector<uint16_t> indices;
    };

    std::vector<uint8_t> transient_ring = std::vector<uint8_t>(4096, 0);
    size_t transient_head = 0;
    uint64_t buffers_created = 0;
    uint64_t update_buffer_calls = 0;
    uint64_t write_buffer_calls = 0;
    size_t last_write_bytes = 0;
    std::vector<CapturedDraw> draws;

    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& desc, const void*, size_t) override {
        auto t = std::make_unique<gfx::Texture>();
        t->desc = desc;
        return t;
    }
    void update_texture(gfx::Texture*, int, const void*, size_t) override {}
    void generate_mips(gfx::Texture*) override {}
    std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind kind, size_t size, const void* data,
                                               gfx::BufferUsage usage) override {
        auto b = std::make_unique<TestBuffer>();
        b->kind = kind;
        b->usage = usage;
        b->size = (std::max<size_t>(size, 16) + 15) & ~size_t(15);
        b->persistent.assign(b->size, 0);
        if (data && size) std::memcpy(b->persistent.data(), data, size);
        b->base = b->persistent.data();
        buffers_created++;
        return b;
    }
    bool update_buffer(gfx::Buffer* buf, const void* data, size_t size) override {
        auto* b = static_cast<TestBuffer*>(buf);
        if (!b || !data || !size || size > b->size) return false;
        update_buffer_calls++;
        const size_t aligned = (size + 15) & ~size_t(15);
        if (aligned <= transient_ring.size()) {
            if (transient_head + aligned > transient_ring.size()) transient_head = 0;
            uint8_t* p = transient_ring.data() + transient_head;
            transient_head += aligned;
            std::memcpy(p, data, size);
            b->base = p;
            return true;
        }
        std::memcpy(b->persistent.data(), data, size);
        b->base = b->persistent.data();
        return true;
    }
    bool write_buffer(gfx::Buffer* buf, size_t offset, const void* data, size_t size) override {
        auto* b = static_cast<TestBuffer*>(buf);
        if (!b || !data || !size || offset >= b->size || size > b->size - offset) return false;
        write_buffer_calls++;
        last_write_bytes = size;
        std::memcpy(b->persistent.data() + offset, data, size);
        b->base = b->persistent.data();
        return true;
    }
    uint64_t insert_fence() override { return 1; }
    bool fence_done(uint64_t) override { return true; }
    std::unique_ptr<gfx::Program> create_program(gfx::Stage stage, const void*, size_t,
                                                 const gfx::ProgramLayout*) override {
        auto p = std::make_unique<gfx::Program>();
        p->stage = stage;
        return p;
    }
    void set_render_target(gfx::Texture*, gfx::Texture*) override {}
    void target_size(int& w, int& h) const override { w = 64; h = 64; }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void set_constants(gfx::Stage, int, const void*, size_t) override {}
    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void draw(const gfx::DrawCall& call) override {
        CapturedDraw cd;
        cd.index_count = call.index_count;
        if (call.stream_count > 0 && call.streams[0].buffer) {
            auto* vb = static_cast<TestBuffer*>(call.streams[0].buffer);
            cd.stride = call.streams[0].stride;
            if (vb->base && call.streams[0].offset < vb->size) {
                const size_t avail = vb->size - call.streams[0].offset;
                cd.vertices.assign(vb->base + call.streams[0].offset, vb->base + call.streams[0].offset + avail);
            }
        }
        if (call.index_buffer && !call.index32 && call.index_count > 0) {
            auto* ib = static_cast<TestBuffer*>(call.index_buffer);
            const size_t byte_off = size_t(call.first_index) * sizeof(uint16_t);
            const size_t byte_len = size_t(call.index_count) * sizeof(uint16_t);
            if (ib->base && byte_off + byte_len <= ib->size) {
                cd.indices.resize(call.index_count);
                std::memcpy(cd.indices.data(), ib->base + byte_off, byte_len);
            }
        }
        draws.push_back(std::move(cd));
    }
    void backbuffer_size(int& w, int& h) const override { w = 64; h = 64; }
    void resize(int, int) override {}
    void present(int) override {
        // Simulate GXM recycling the per-frame transient ring after present().
        std::memset(transient_ring.data(), 0xDD, transient_ring.size());
        transient_head = 0;
    }
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
};

Material* make_dummy_material(gfx::Device* dev) {
    auto* sh = new Shader();
    sh->name = "Test/TilemapDummy";
    auto sd = std::make_shared<ShaderData>();
    sd->name = sh->name;
    sd->ok = true;
    SubShader sub;
    ShaderPass pass;
    ProgramVariant vv;
    vv.program = std::shared_ptr<gfx::Program>(dev->create_program(gfx::Stage::Vertex, nullptr, 0));
    pass.vs.variants.push_back(std::move(vv));
    ProgramVariant pv;
    pv.program = std::shared_ptr<gfx::Program>(dev->create_program(gfx::Stage::Fragment, nullptr, 0));
    pass.ps.variants.push_back(std::move(pv));
    sub.passes.push_back(std::move(pass));
    sd->subshaders.push_back(std::move(sub));
    sh->data = std::move(sd);

    auto* mat = new Material();
    mat->name = sh->name;
    mat->shader = sh;
    mat->render_queue = 3000;
    return mat;
}

Sprite* make_sized_quad_sprite(Texture2D* tex, float w, float h) {
    auto* sp = new Sprite();
    sp->texture = tex;
    sp->rect = {0, 0, w * 16.0f, h * 16.0f};
    sp->pixels_per_unit = 16.0f;
    sp->pivot_norm = {0.5f, 0.5f};
    sp->build_fallback_quad();
    return sp;
}

void test_gpu_cache_and_patch_invariants() {
    set_tilemap_anim_cache_for_test(0);  // exercise the uncached in-place write_buffer / rebuild fallback path
    TransientRingTestDevice fake;
    set_device_for_test(&fake);

    Material* mat = make_dummy_material(&fake);
    auto* tex_a = new Texture2D();
    auto* tex_b = new Texture2D();

    // 1. Animated chunk GPU VB survives transient-ring recycling across frames (uses write_buffer, not update_buffer).
    {
        Sprite* s0 = make_sized_quad_sprite(tex_a, 1.0f, 1.0f);
        Sprite* s1 = make_sized_quad_sprite(tex_a, 0.5f, 0.5f);
        auto* go = new GameObject();
        go->add_component(new Transform());
        auto* tm = new Tilemap();
        tm->tile_anchor = {0, 0, 0};
        tm->matrices.push_back(Matrix4::identity());
        tm->colors.push_back({1, 1, 1, 1});
        Tilemap::CellData cd;
        cd.sprite = s0;
        cd.animated = true;
        cd.anim.sprites = {s0, s1};
        cd.anim.speed = 1.0f;
        tm->set_cell({0, 0, 0}, nullptr, cd);
        go->add_component(tm);
        auto* r = new TilemapRenderer();
        r->set_shared_material(0, mat);
        go->add_component(r);

        player::state.time = 0.0;
        fake.draws.clear();
        draw_tilemap(nullptr, r, nullptr, 0);
        const uint64_t bufs_after_f0 = fake.buffers_created;

        player::state.time = 1.0;  // switch to 0.5x0.5 quad -> patches VB in place
        fake.draws.clear();
        draw_tilemap(nullptr, r, nullptr, 0);
        expect(fake.buffers_created == bufs_after_f0 && fake.write_buffer_calls == 1 && fake.update_buffer_calls == 0,
               "animated patch uses write_buffer (never transient update_buffer) without reallocating buffers");

        // Clobber the transient ring across multiple frames without advancing animation time (paused/slow tile).
        for (int i = 0; i < 3; i++) fake.present(0);
        fake.draws.clear();
        draw_tilemap(nullptr, r, nullptr, 0);
        bool verts_intact = fake.draws.size() == 1 && fake.draws[0].stride >= 20 &&
                            fake.draws[0].vertices.size() >= size_t(fake.draws[0].stride) * 4;
        if (verts_intact) {
            const float want_x[4] = {-0.25f, -0.25f, 0.25f, 0.25f};
            const float want_y[4] = {-0.25f, 0.25f, 0.25f, -0.25f};
            for (int v = 0; v < 4; v++) {
                float pos[3] = {};
                std::memcpy(pos, fake.draws[0].vertices.data() + size_t(v) * fake.draws[0].stride, sizeof pos);
                if (!near(pos[0], want_x[v]) || !near(pos[1], want_y[v])) verts_intact = false;
            }
        }
        expect(verts_intact, "animated chunk vertices stay intact after transient ring recycle");

        player::state.time = 0.0;
        retire_object(go);
        retire_object(s0);
        retire_object(s1);
        flush_graveyard();
    }

    // 2. Animated tile built from a 4-vertex non-standard-quad mesh (0,1,2,2,1,3) rebuilds when switching to a standard
    //    quad (0,1,2,0,2,3) instead of patching vertices under the old strip indices.
    {
        Sprite* strip = make_sized_quad_sprite(tex_a, 1.0f, 1.0f);
        // Tight 4-vertex mesh using triangle-strip winding 0,1,2,2,1,3 (not standard quad 0,1,2,0,2,3).
        strip->positions = {{-0.5f, -0.5f, 0}, {-0.5f, 0.5f, 0}, {0.5f, -0.5f, 0}, {0.5f, 0.5f, 0}};
        strip->indices = {0, 1, 2, 2, 1, 3};
        strip->recompute_bounds();
        Sprite* quad = make_sized_quad_sprite(tex_a, 1.0f, 1.0f);

        auto* go = new GameObject();
        go->add_component(new Transform());
        auto* tm = new Tilemap();
        tm->tile_anchor = {0, 0, 0};
        tm->matrices.push_back(Matrix4::identity());
        tm->colors.push_back({1, 1, 1, 1});
        Tilemap::CellData cd;
        cd.sprite = strip;
        cd.animated = true;
        cd.anim.sprites = {strip, quad};
        cd.anim.speed = 1.0f;
        tm->set_cell({0, 0, 0}, nullptr, cd);
        go->add_component(tm);
        auto* r = new TilemapRenderer();
        r->set_shared_material(0, mat);
        go->add_component(r);

        player::state.time = 0.0;
        fake.draws.clear();
        draw_tilemap(nullptr, r, nullptr, 0);
        const std::vector<uint16_t> strip_idx = {0, 1, 2, 2, 1, 3};
        const std::vector<uint16_t> quad_idx = {0, 1, 2, 0, 2, 3};
        expect(fake.draws.size() == 1 && fake.draws[0].indices == strip_idx,
               "non-standard 4-vert initial frame draws with its own indices (0,1,2,2,1,3)");
        const uint64_t bufs_f0 = fake.buffers_created;

        player::state.time = 1.0;  // switch from strip (0,1,2,2,1,3) to standard quad (0,1,2,0,2,3)
        fake.draws.clear();
        draw_tilemap(nullptr, r, nullptr, 0);
        expect(fake.buffers_created > bufs_f0 && fake.draws.size() == 1 && fake.draws[0].indices == quad_idx,
               "switching from non-standard 4-vert mesh to standard quad rebuilds IB to 0,1,2,0,2,3");

        player::state.time = 0.0;  // switching back to strip also rebuilds IB to 0,1,2,2,1,3
        const uint64_t bufs_f1 = fake.buffers_created;
        fake.draws.clear();
        draw_tilemap(nullptr, r, nullptr, 0);
        expect(fake.buffers_created > bufs_f1 && fake.draws.size() == 1 && fake.draws[0].indices == strip_idx,
               "switching from standard quad to non-standard 4-vert mesh rebuilds IB to 0,1,2,2,1,3");

        retire_object(go);
        retire_object(strip);
        retire_object(quad);
        flush_graveyard();
    }

    // 3. Split static/animated chunk: static tiles live in a Static VB built/uploaded once (collapsing
    //    alternating static textures), animated tiles live in a small Dynamic VB patched in place while frames
    //    stay within non-overlapping bounds, and fall back to strict cell order when a frame overlaps neighbors.
    {
        Sprite* a_unit = make_sized_quad_sprite(tex_a, 1.0f, 1.0f);
        Sprite* a_small = make_sized_quad_sprite(tex_a, 0.6f, 0.6f);
        Sprite* a_wide = make_sized_quad_sprite(tex_a, 3.0f, 3.0f);
        Sprite* b_unit = make_sized_quad_sprite(tex_b, 1.0f, 1.0f);

        auto* go = new GameObject();
        go->add_component(new Transform());
        auto* tm = new Tilemap();
        tm->tile_anchor = {0, 0, 0};
        tm->matrices.push_back(Matrix4::identity());
        tm->colors.push_back({1, 1, 1, 1});
        tm->sprites.push_back(a_unit);
        tm->sprites.push_back(b_unit);
        Tilemap::CellData cd;
        cd.sprite = a_unit;
        cd.animated = true;
        cd.anim.sprites = {a_unit, a_small, a_wide};
        cd.anim.speed = 1.0f;
        tm->set_cell({0, 0, 0}, nullptr, cd);
        auto& c1 = tm->cell({1, 0, 0}); c1.sprite = 1; c1.color = 0; c1.matrix = 0;  // static tex B
        auto& c2 = tm->cell({2, 0, 0}); c2.sprite = 0; c2.color = 0; c2.matrix = 0;  // static tex A
        auto& c3 = tm->cell({3, 0, 0}); c3.sprite = 1; c3.color = 0; c3.matrix = 0;  // static tex B
        go->add_component(tm);
        auto* r = new TilemapRenderer();
        r->set_shared_material(0, mat);
        go->add_component(r);

        // Frame 0: non-overlapping -> static VB buckets B(2 tiles)+A(1 tile) into 2 draws, anim VB draws A(1 tile) = 3 draws.
        player::state.time = 0.0;
        fake.draws.clear();
        draw_tilemap(nullptr, r, nullptr, 0);
        expect(fake.draws.size() == 3 && fake.draws[0].index_count == 12 && fake.draws[1].index_count == 6 &&
                   fake.draws[2].index_count == 6,
               "split chunk buckets alternating static tiles (2 draws) separately from animated tiles (1 draw)");
        const uint64_t bufs_f0 = fake.buffers_created;
        const uint64_t writes_f0 = fake.write_buffer_calls;
        const TilemapCacheStats st_f0 = tilemap_cache_stats(r);
        expect(st_f0.static_uploads == 1 && st_f0.anim_uploads == 1, "split chunk uploads static and anim VBs once");

        // Frame 1: (0,0) shrinks to 0.6x0.6 -> patches ONLY the 1-tile animated VB (4 verts * 20 B = 80 B); static untouched.
        player::state.time = 1.0;
        fake.draws.clear();
        draw_tilemap(nullptr, r, nullptr, 0);
        const TilemapCacheStats st_f1 = tilemap_cache_stats(r);
        expect(fake.buffers_created == bufs_f0 && fake.write_buffer_calls == writes_f0 + 1 &&
                   fake.last_write_bytes == 4 * 20 && fake.draws.size() == 3 && st_f1.static_uploads == 1,
               "animated frame inside non-overlapping bounds patches only the small animated VB without touching static VB");

        // Frame 2: (0,0) grows to 3x3 (overlaps (1,0)) -> falls back to unsplit strict cell order (4 draws).
        player::state.time = 2.0;
        fake.draws.clear();
        draw_tilemap(nullptr, r, nullptr, 0);
        expect(fake.buffers_created > bufs_f0 && fake.draws.size() == 4 &&
                   fake.draws[0].index_count == 6 && fake.draws[1].index_count == 6 &&
                   fake.draws[2].index_count == 6 && fake.draws[3].index_count == 6,
               "animated frame exceeding non-overlapping bounds falls back to strict cell order (4 draws)");

        player::state.time = 0.0;
        retire_object(go);
        retire_object(a_unit);
        retire_object(a_small);
        retire_object(a_wide);
        retire_object(b_unit);
        flush_graveyard();
    }

    // 5. Animated frame texture switch in a split chunk rebuilds only the animated layer (reusing anim VB/IB
    //    when index layout is unchanged) and never touches or re-uploads the static VB.
    {
        Sprite* sa = make_sized_quad_sprite(tex_a, 1.0f, 1.0f);
        Sprite* sb = make_sized_quad_sprite(tex_b, 1.0f, 1.0f);
        auto* go = new GameObject();
        go->add_component(new Transform());
        auto* tm = new Tilemap();
        tm->tile_anchor = {0, 0, 0};
        tm->matrices.push_back(Matrix4::identity());
        tm->colors.push_back({1, 1, 1, 1});
        tm->sprites.push_back(sa);
        for (int x = 0; x < 10; x++) {
            auto& c = tm->cell({x, 0, 0});
            c.sprite = 0; c.color = 0; c.matrix = 0;
        }
        Tilemap::CellData cd;
        cd.sprite = sa;
        cd.animated = true;
        cd.anim.sprites = {sa, sb};  // switches texture from tex_a to tex_b
        cd.anim.speed = 1.0f;
        tm->set_cell({0, 1, 0}, nullptr, cd);
        tm->set_cell({1, 1, 0}, nullptr, cd);
        go->add_component(tm);
        auto* r = new TilemapRenderer();
        r->set_shared_material(0, mat);
        go->add_component(r);

        player::state.time = 0.0;
        fake.draws.clear();
        draw_tilemap(nullptr, r, nullptr, 0);
        const uint64_t bufs_f0 = fake.buffers_created;
        const uint64_t writes_f0 = fake.write_buffer_calls;

        // Frame 1: animated tiles switch tex_a -> tex_b. Static VB (10 tiles) stays untouched; anim VB (2 tiles = 160 B)
        // is updated in place via write_buffer without recreating buffers.
        player::state.time = 1.0;
        fake.draws.clear();
        draw_tilemap(nullptr, r, nullptr, 0);
        const TilemapCacheStats st = tilemap_cache_stats(r);
        expect(st.static_uploads == 1 && st.anim_rebuilds == 1 && fake.buffers_created == bufs_f0 &&
                   fake.write_buffer_calls == writes_f0 + 1 && fake.last_write_bytes == 2 * 4 * 20,
               "animated texture switch updates only the 2-tile anim VB via write_buffer and leaves static VB untouched");

        player::state.time = 0.0;
        retire_object(go);
        retire_object(sa);
        retire_object(sb);
        flush_graveyard();
    }

    // 6. prewarm_tilemap prebuilds all chunks, uploads static+anim VBs and all animated-frame textures up front,
    //    and keeps prewarmed chunks resident past maxFrameAge/maxChunkCount.
    {
        auto* tex_anim1 = new Texture2D();
        tex_anim1->width = 4;
        tex_anim1->height = 4;
        tex_anim1->pixels.assign(4 * 4 * 4, 255);
        tex_anim1->dirty = true;

        Sprite* s0 = make_sized_quad_sprite(tex_a, 1.0f, 1.0f);
        Sprite* s1 = make_sized_quad_sprite(tex_anim1, 1.0f, 1.0f);
        Scene sc = make_scene();
        sc.r->set_shared_material(0, mat);
        sc.r->max_chunk_count = 4;
        sc.r->max_frame_age = 2;
        Tilemap::CellData cd;
        cd.sprite = s0;
        cd.animated = true;
        cd.anim.sprites = {s0, s1};
        cd.anim.speed = 1.0f;
        sc.tm->set_cell({13, 13, 0}, nullptr, cd);

        player::state.time = 0.0;
        prewarm_tilemap(sc.r);
        const TilemapCacheStats st0 = tilemap_cache_stats(sc.r);
        expect(st0.chunks == 16 && st0.built == 16 && st0.static_uploads == 16 && st0.anim_uploads == 1,
               "prewarm_tilemap builds and uploads all 16 chunks up front");
        expect(!tex_anim1->dirty && tex_anim1->tex != nullptr,
               "prewarm_tilemap resolves and uploads animated-frame textures before that frame is drawn");

        // Advance past max_frame_age viewing only 4 chunks, then pan to the far corner: 0 evictions, 0 new builds.
        tilemap_prepare_view(sc.r, view(0, 0), 1, true);
        tilemap_prepare_view(sc.r, view(0, 0), 20, true);
        expect(tilemap_cache_stats(sc.r).built == 16, "prewarmed chunks are not evicted past maxFrameAge");
        const uint64_t builds_before_pan = tilemap_cache_stats(sc.r).builds;
        tilemap_prepare_view(sc.r, view(8.5f, 8.5f), 21, true);
        expect(tilemap_cache_stats(sc.r).builds == builds_before_pan,
               "panning to a prewarmed off-screen chunk triggers 0 new builds");

        free_scene(sc);
        retire_object(s0);
        retire_object(s1);
        retire_object(tex_anim1);
        flush_graveyard();
    }

    // 7. Review invariants: disabled/inactive renderers are not prewarmed, over-budget maps keep eviction active,
    //    and prebuilt animated chunks keep conservative all-frames culling bounds.
    {
        // Disabled and inactive renderers skipped by prewarm_scene_tilemaps().
        Scene sc_dis = make_scene();
        sc_dis.r->set_shared_material(0, mat);
        set_renderer_enabled(sc_dis.r, false);
        Scene sc_inact = make_scene();
        sc_inact.r->set_shared_material(0, mat);
        sc_inact.go->set_active_self(false);
        prewarm_scene_tilemaps();
        expect(tilemap_cache_stats(sc_dis.r).built == 0, "disabled TilemapRenderer is skipped by prewarm_scene_tilemaps");
        expect(tilemap_cache_stats(sc_inact.r).built == 0, "inactive TilemapRenderer is skipped by prewarm_scene_tilemaps");
        free_scene(sc_dis);
        free_scene(sc_inact);

        // Over-budget tilemap skips chunk prewarm and retains max_frame_age eviction.
        Scene sc_big = make_scene();
        sc_big.r->set_shared_material(0, mat);
        sc_big.r->max_chunk_count = 4;
        sc_big.r->max_frame_age = 2;
        prewarm_tilemap(sc_big.r, /*byte_budget=*/256);
        expect(tilemap_cache_stats(sc_big.r).built == 0, "over-budget tilemap skips chunk prewarm");
        tilemap_prepare_view(sc_big.r, view(0, 0), 1, true);
        tilemap_prepare_view(sc_big.r, view(8.5f, 8.5f), 2, true);
        expect(tilemap_cache_stats(sc_big.r).built > 4, "lazy build populates chunks for over-budget tilemap");
        tilemap_prepare_view(sc_big.r, view(8.5f, 8.5f), 20, true);
        expect(tilemap_cache_stats(sc_big.r).built <= 4, "over-budget tilemap still evicts chunks past maxFrameAge");
        free_scene(sc_big);

        // Prebuilt animated chunk with narrow frame 0 (0.2 wide) and wide frame 1 (4.0 wide) uses all-frames bounds.
        Sprite* narrow = make_sized_quad_sprite(tex_a, 0.2f, 0.2f);
        Sprite* wide = make_sized_quad_sprite(tex_b, 4.0f, 4.0f);
        auto* go = new GameObject();
        go->add_component(new Transform());
        auto* tm = new Tilemap();
        tm->tile_anchor = {0, 0, 0};
        tm->matrices.push_back(Matrix4::identity());
        tm->colors.push_back({1, 1, 1, 1});
        Tilemap::CellData cd;
        cd.sprite = narrow;
        cd.animated = true;
        cd.anim.sprites = {narrow, wide};
        cd.anim.speed = 1.0f;
        tm->set_cell({0, 0, 0}, nullptr, cd);
        go->add_component(tm);
        auto* r = new TilemapRenderer();
        r->set_shared_material(0, mat);
        go->add_component(r);

        player::state.time = 0.0;
        prewarm_tilemap(r);
        // Viewport centered at (2.2, 0) with half-extent 1.0 covers [1.2, 3.2]: outside narrow [-0.1, 0.1]
        // but overlapping wide [-2.0, 2.0]. Conservative all-frames bounds must keep the chunk visible.
        const size_t vis = tilemap_prepare_view(r, view(2.2f, 0.0f), 1, true);
        expect(vis == 1, "prebuilt animated chunk keeps conservative all-frames bounds so wider later frame is not culled");

        retire_object(go);
        retire_object(narrow);
        retire_object(wide);
        flush_graveyard();
    }

    // 4. Overlap tolerance in can_bucket rejects sub-millimetre (5e-4) overlap that old 1e-3 tolerance allowed.
    {
        Sprite* slight_a = make_sized_quad_sprite(tex_a, 1.0005f, 1.0f);
        Sprite* slight_b = make_sized_quad_sprite(tex_b, 1.0005f, 1.0f);
        auto* go = new GameObject();
        go->add_component(new Transform());
        auto* tm = new Tilemap();
        tm->tile_anchor = {0, 0, 0};
        tm->matrices.push_back(Matrix4::identity());
        tm->colors.push_back({1, 1, 1, 1});
        tm->sprites.push_back(slight_a);
        tm->sprites.push_back(slight_b);
        auto& c0 = tm->cell({0, 0, 0}); c0.sprite = 0; c0.color = 0; c0.matrix = 0;
        auto& c1 = tm->cell({1, 0, 0}); c1.sprite = 1; c1.color = 0; c1.matrix = 0;
        auto& c2 = tm->cell({2, 0, 0}); c2.sprite = 0; c2.color = 0; c2.matrix = 0;
        go->add_component(tm);
        auto* r = new TilemapRenderer();
        r->set_shared_material(0, mat);
        go->add_component(r);

        fake.draws.clear();
        draw_tilemap(nullptr, r, nullptr, 0);
        expect(fake.draws.size() == 3, "5e-4 sprite overlap is not bucketed (preserves 3 strict-order draws)");

        retire_object(go);
        retire_object(slight_a);
        retire_object(slight_b);
        flush_graveyard();
    }

    retire_object(mat->shader);
    retire_object(mat);
    retire_object(tex_a);
    retire_object(tex_b);
    flush_graveyard();
    set_device_for_test(nullptr);
    set_tilemap_anim_cache_for_test(-1);
}

void test_anim_snapshot_cache() {
    set_tilemap_anim_cache_for_test(1);
    set_tilemap_anim_cache_budget_for_test(0);
    TransientRingTestDevice fake;
    set_device_for_test(&fake);

    Material* mat = make_dummy_material(&fake);
    auto* tex_a = new Texture2D();
    auto* tex_b = new Texture2D();

    // 1. Split chunk (10 static + 2 animated tiles switching textures): static VB uploaded once and never duplicated
    //    in snapshots; cycling animated frames hits cached snapshots with 0 builds, 0 uploads, and 0 buffer allocs.
    {
        Sprite* sa = make_sized_quad_sprite(tex_a, 1.0f, 1.0f);
        Sprite* sb = make_sized_quad_sprite(tex_b, 0.5f, 0.5f);
        auto* go = new GameObject();
        go->add_component(new Transform());
        auto* tm = new Tilemap();
        tm->tile_anchor = {0, 0, 0};
        tm->matrices.push_back(Matrix4::identity());
        tm->colors.push_back({1, 1, 1, 1});
        tm->sprites.push_back(sa);
        for (int x = 0; x < 10; x++) {
            auto& c = tm->cell({x, 0, 0});
            c.sprite = 0; c.color = 0; c.matrix = 0;
        }
        Tilemap::CellData cd;
        cd.sprite = sa;
        cd.animated = true;
        cd.anim.sprites = {sa, sb};
        cd.anim.speed = 1.0f;
        tm->set_cell({0, 1, 0}, nullptr, cd);
        tm->set_cell({1, 1, 0}, nullptr, cd);
        go->add_component(tm);
        auto* r = new TilemapRenderer();
        r->set_shared_material(0, mat);
        go->add_component(r);

        const size_t anim_vb = (2 * 4 * 20 + 15) & ~size_t(15);  // 160 B (anim layer only, not 10 static tiles!)
        const size_t anim_ib = (2 * 6 * 2 + 15) & ~size_t(15);   // 32 B

        player::state.time = 0.0;
        fake.draws.clear();
        draw_tilemap(nullptr, r, nullptr, 0);
        const uint64_t bufs_f0 = fake.buffers_created;
        TilemapCacheStats st0 = tilemap_cache_stats(r);
        expect(st0.static_uploads == 1 && st0.anim_uploads == 1 && st0.anim_snapshots == 1 &&
                   st0.anim_snapshot_bytes == anim_vb + anim_ib,
               "snapshot cache: split chunk snapshots only the 2-tile anim layer (static layer untouched)");

        player::state.time = 1.0;  // texture switch tex_a -> tex_b (same IB topology -> shares anim IB)
        fake.draws.clear();
        draw_tilemap(nullptr, r, nullptr, 0);
        const uint64_t bufs_f1 = fake.buffers_created;
        TilemapCacheStats st1 = tilemap_cache_stats(r);
        expect(st1.static_uploads == 1 && st1.anim_rebuilds == 1 && bufs_f1 == bufs_f0 + 1 &&
                   fake.write_buffer_calls == 0 && st1.anim_snapshots == 2 &&
                   st1.anim_snapshot_bytes == 2 * anim_vb + anim_ib,
               "snapshot cache: texture switch in split chunk shares anim IB and never re-uploads static layer");

        // Cycle back after transient ring recycles: 0 builds, 0 uploads, 0 allocs, exact vertices.
        for (int i = 0; i < 3; i++) fake.present(0);
        player::state.time = 2.0;  // frame 0 (1x1)
        fake.draws.clear();
        draw_tilemap(nullptr, r, nullptr, 0);
        TilemapCacheStats st2 = tilemap_cache_stats(r);
        expect(fake.buffers_created == bufs_f1 && fake.write_buffer_calls == 0 && st2.builds == st1.builds &&
                   st2.anim_uploads == st1.anim_uploads && st2.anim_rebuilds == st1.anim_rebuilds &&
                   fake.draws.size() == 2,
               "snapshot cache: cycling back to frame 0 is a zero-build zero-upload hit");

        player::state.time = 3.0;  // frame 1 (0.5x0.5)
        fake.draws.clear();
        draw_tilemap(nullptr, r, nullptr, 0);
        TilemapCacheStats st3 = tilemap_cache_stats(r);
        expect(fake.buffers_created == bufs_f1 && st3.builds == st1.builds && st3.anim_uploads == st1.anim_uploads &&
                   fake.draws.size() == 2,
               "snapshot cache: cycling back to frame 1 is a zero-build zero-upload hit");
        float pos1[3] = {};
        if (fake.draws.size() == 2 && fake.draws[1].vertices.size() >= 12)
            std::memcpy(pos1, fake.draws[1].vertices.data(), sizeof pos1);
        expect(near(pos1[0], -0.25f) && near(pos1[1], 0.75f),
               "snapshot cache: cached split anim frame 1 vertices are exact");

        // Cell edit invalidates cached snapshots and rebuilds cleanly.
        tm->find({0, 1, 0})->color = tm->add_color({1, 0, 0, 1});
        tm->touch_cell({0, 1, 0});
        fake.draws.clear();
        draw_tilemap(nullptr, r, nullptr, 0);
        expect(tilemap_cache_stats(r).anim_snapshots == 1 && tilemap_cache_stats(r).builds == st1.builds + 1,
               "snapshot cache: cell edit clears stale snapshots and rebuilds");

        invalidate_tilemap_geometry();
        TilemapCacheStats st_inv = tilemap_cache_stats(r);
        expect(st_inv.anim_snapshots == 0 && st_inv.anim_snapshot_bytes == 0,
               "snapshot cache: invalidate_tilemap_geometry clears snapshots and accounted bytes");

        player::state.time = 0.0;
        retire_object(go);
        retire_object(sa);
        retire_object(sb);
        flush_graveyard();
    }

    // 2. Multi-animation chunk (2 distinct animations) caches all 4 (f0, f1) tuples and cycles with 0 builds/uploads.
    {
        Sprite* s0 = make_sized_quad_sprite(tex_a, 1.0f, 1.0f);
        Sprite* s1 = make_sized_quad_sprite(tex_a, 0.5f, 0.5f);
        auto* go = new GameObject();
        go->add_component(new Transform());
        auto* tm = new Tilemap();
        tm->tile_anchor = {0, 0, 0};
        tm->matrices.push_back(Matrix4::identity());
        tm->colors.push_back({1, 1, 1, 1});
        Tilemap::CellData cd1;
        cd1.sprite = s0;
        cd1.animated = true;
        cd1.anim.sprites = {s0, s1};
        cd1.anim.speed = 1.0f;  // changes every 1.0 s
        Tilemap::CellData cd2 = cd1;
        cd2.anim.speed = 2.0f;  // changes every 0.5 s
        tm->set_cell({0, 0, 0}, nullptr, cd1);
        tm->set_cell({1, 0, 0}, nullptr, cd2);
        go->add_component(tm);
        auto* r = new TilemapRenderer();
        r->set_shared_material(0, mat);
        go->add_component(r);

        // Warm all 4 combinations: t = 0.0 (0,0), 0.5 (0,1), 1.0 (1,0), 1.5 (1,1).
        for (double t : {0.0, 0.5, 1.0, 1.5}) {
            player::state.time = t;
            draw_tilemap(nullptr, r, nullptr, 0);
        }
        const TilemapCacheStats warm = tilemap_cache_stats(r);
        const uint64_t bufs_warm = fake.buffers_created;
        expect(warm.anim_snapshots == 4, "snapshot cache: multi-anim chunk caches all 4 frame combinations");

        // Non-tick frames and cycling back through all 4 combinations trigger 0 builds and 0 uploads.
        for (double t : {1.6, 2.0, 2.5, 3.0, 3.5}) {
            player::state.time = t;
            draw_tilemap(nullptr, r, nullptr, 0);
        }
        const TilemapCacheStats after = tilemap_cache_stats(r);
        expect(after.builds == warm.builds && after.anim_uploads == warm.anim_uploads &&
                   fake.buffers_created == bufs_warm,
               "snapshot cache: multi-anim chunk cycles through all 4 tuples with 0 builds and 0 uploads");

        player::state.time = 0.0;
        retire_object(go);
        retire_object(s0);
        retire_object(s1);
        flush_graveyard();
    }

    // 3. Non-standard mesh <-> standard quad IB cycling, tight-budget LRU eviction, and anim_time_shift fallback.
    {
        Sprite* strip = make_sized_quad_sprite(tex_a, 1.0f, 1.0f);
        strip->positions = {{-0.5f, -0.5f, 0}, {-0.5f, 0.5f, 0}, {0.5f, -0.5f, 0}, {0.5f, 0.5f, 0}};
        strip->indices = {0, 1, 2, 2, 1, 3};
        strip->recompute_bounds();
        Sprite* quad = make_sized_quad_sprite(tex_a, 0.6f, 0.6f);
        Sprite* small = make_sized_quad_sprite(tex_b, 0.4f, 0.4f);

        auto* go = new GameObject();
        go->add_component(new Transform());
        auto* tm = new Tilemap();
        tm->tile_anchor = {0, 0, 0};
        tm->matrices.push_back(Matrix4::identity());
        tm->colors.push_back({1, 1, 1, 1});
        Tilemap::CellData cd;
        cd.sprite = strip;
        cd.animated = true;
        cd.anim.sprites = {strip, quad, small};
        cd.anim.speed = 1.0f;
        tm->set_cell({0, 0, 0}, nullptr, cd);
        go->add_component(tm);
        auto* r = new TilemapRenderer();
        r->set_shared_material(0, mat);
        go->add_component(r);

        const std::vector<uint16_t> strip_idx = {0, 1, 2, 2, 1, 3};
        const std::vector<uint16_t> quad_idx = {0, 1, 2, 0, 2, 3};
        player::state.time = 0.0;
        fake.draws.clear();
        draw_tilemap(nullptr, r, nullptr, 0);
        expect(fake.draws.size() == 1 && fake.draws[0].indices == strip_idx, "snapshot cache: frame 0 draws strip IB");

        player::state.time = 1.0;
        fake.draws.clear();
        draw_tilemap(nullptr, r, nullptr, 0);
        expect(fake.draws.size() == 1 && fake.draws[0].indices == quad_idx, "snapshot cache: frame 1 draws quad IB");
        const uint64_t bufs_warm = fake.buffers_created;
        const uint64_t builds_warm = tilemap_cache_stats(r).builds;

        player::state.time = 3.0;  // back to strip
        fake.draws.clear();
        draw_tilemap(nullptr, r, nullptr, 0);
        expect(fake.buffers_created == bufs_warm && tilemap_cache_stats(r).builds == builds_warm &&
                   fake.draws.size() == 1 && fake.draws[0].indices == strip_idx,
               "snapshot cache: returning to strip hits cached strip IB with 0 allocs and 0 builds");

        // Tight budget: room for at most 2 snapshots (1-tile VB=80B, IB=16B -> 2*80+2*16 = 192B).
        invalidate_tilemap_geometry();
        const size_t tight_budget = 2 * 80 + 2 * 16;
        set_tilemap_anim_cache_budget_for_test(tight_budget);
        for (double t : {0.0, 1.0, 2.0}) {
            player::state.time = t;
            draw_tilemap(nullptr, r, nullptr, 0);
        }
        TilemapCacheStats st_b = tilemap_cache_stats(r);
        expect(st_b.anim_snapshots <= 2 && st_b.anim_snapshot_bytes <= tight_budget,
               "snapshot cache: global GPU budget evicts oldest inactive snapshots");

        // Returning to evicted frame 0 (strip) still draws exact strip indices within budget.
        player::state.time = 3.0;
        fake.draws.clear();
        draw_tilemap(nullptr, r, nullptr, 0);
        expect(fake.draws.size() == 1 && fake.draws[0].indices == strip_idx &&
                   tilemap_cache_stats(r).anim_snapshot_bytes <= tight_budget,
               "snapshot cache: returning to evicted frame renders exact strip IB within budget");

        // Per-cell anim_time_shift != 0 falls back cleanly without snapshotting.
        set_tilemap_anim_cache_budget_for_test(0);
        tm->set_animation_time(*tm->find({0, 0, 0}), 0.5);
        player::state.time = 0.0;
        draw_tilemap(nullptr, r, nullptr, 0);
        expect(tilemap_cache_stats(r).anim_snapshots == 0,
               "snapshot cache: anim_time_shift != 0 falls back cleanly without caching snapshots");

        player::state.time = 0.0;
        retire_object(go);
        retire_object(strip);
        retire_object(quad);
        retire_object(small);
        flush_graveyard();
    }

    retire_object(mat->shader);
    retire_object(mat);
    retire_object(tex_a);
    retire_object(tex_b);
    flush_graveyard();
    set_device_for_test(nullptr);
    set_tilemap_anim_cache_budget_for_test(0);
    set_tilemap_anim_cache_for_test(-1);
}

void test_secondary_texture_batching_and_16_frame_cache() {
    TransientRingTestDevice fake;
    set_device_for_test(&fake);

    Material* mat = make_dummy_material(&fake);
    auto* tex_main = new Texture2D();
    auto* tex_sec1 = new Texture2D();
    auto* tex_sec2 = new Texture2D();

    // 1. Distinct sprites sharing identical (name, texture) secondary textures collapse into a single draw in both
    //    Chunk mode and Individual mode, while mismatched texture/name/presence stay in separate draws.
    {
        set_tilemap_anim_cache_for_test(0);
        Sprite* s_a1 = make_sized_quad_sprite(tex_main, 1.0f, 1.0f);
        Sprite* s_a2 = make_sized_quad_sprite(tex_main, 1.0f, 1.0f);
        Sprite* s_b = make_sized_quad_sprite(tex_main, 1.0f, 1.0f);
        Sprite* s_name = make_sized_quad_sprite(tex_main, 1.0f, 1.0f);
        Sprite* s_none = make_sized_quad_sprite(tex_main, 1.0f, 1.0f);
        s_a1->secondary_textures.push_back({"_SecondTex", tex_sec1});
        s_a2->secondary_textures.push_back({"_SecondTex", tex_sec1});
        s_b->secondary_textures.push_back({"_SecondTex", tex_sec2});
        s_name->secondary_textures.push_back({"_OtherTex", tex_sec1});

        auto* go = new GameObject();
        go->add_component(new Transform());
        auto* tm = new Tilemap();
        tm->tile_anchor = {0, 0, 0};
        tm->matrices.push_back(Matrix4::identity());
        tm->colors.push_back({1, 1, 1, 1});
        tm->sprites = {s_a1, s_a2, s_b, s_name, s_none};
        // Two tiles using distinct sprites s_a1 and s_a2 with the same secondary texture binding.
        auto& c0 = tm->cell({0, 0, 0}); c0.sprite = 0; c0.color = 0; c0.matrix = 0;
        auto& c1 = tm->cell({1, 0, 0}); c1.sprite = 1; c1.color = 0; c1.matrix = 0;
        go->add_component(tm);
        auto* r = new TilemapRenderer();
        r->set_shared_material(0, mat);
        go->add_component(r);

        fake.draws.clear();
        draw_tilemap(nullptr, r, nullptr, 0);
        expect(fake.draws.size() == 1 && fake.draws[0].indices.size() == 12,
               "secondary textures: distinct sprites with matching secondary texture batch into 1 chunk draw");

        // Individual mode: same two tiles also batch into 1 draw.
        const uint32_t pair_tiles[2] = {0, 1};
        fake.draws.clear();
        draw_tilemap(nullptr, r, pair_tiles, 2);
        expect(fake.draws.size() == 1 && fake.draws[0].indices.size() == 12,
               "secondary textures: distinct sprites with matching secondary texture batch into 1 individual draw");

        // Add tiles with different secondary texture, different property name, and no secondary texture:
        // must produce 4 distinct draws (never merge secondary-textured run with non-secondary-textured tile).
        auto& c2 = tm->cell({2, 0, 0}); c2.sprite = 2; c2.color = 0; c2.matrix = 0;
        auto& c3 = tm->cell({3, 0, 0}); c3.sprite = 3; c3.color = 0; c3.matrix = 0;
        auto& c4 = tm->cell({4, 0, 0}); c4.sprite = 4; c4.color = 0; c4.matrix = 0;
        fake.draws.clear();
        draw_tilemap(nullptr, r, nullptr, 0);
        expect(fake.draws.size() == 4,
               "secondary textures: mismatched texture, name, or empty secondary list split into 4 distinct chunk draws");

        const uint32_t all_tiles[5] = {0, 1, 2, 3, 4};
        fake.draws.clear();
        draw_tilemap(nullptr, r, all_tiles, 5);
        expect(fake.draws.size() == 4,
               "secondary textures: mismatched texture, name, or empty secondary list split into 4 distinct individual draws");

        retire_object(go);
        retire_object(s_a1);
        retire_object(s_a2);
        retire_object(s_b);
        retire_object(s_name);
        retire_object(s_none);
        flush_graveyard();
    }

    // 2. Animated tiles with identical secondary textures across frames patch in place (anim_rebuilds == 0),
    //    and fall back to RebuildAnim when a later frame switches to a different secondary texture.
    {
        set_tilemap_anim_cache_for_test(0);
        Sprite* sf0 = make_sized_quad_sprite(tex_main, 1.0f, 1.0f);
        Sprite* sf1 = make_sized_quad_sprite(tex_main, 0.8f, 0.8f);
        Sprite* sf2 = make_sized_quad_sprite(tex_main, 0.6f, 0.6f);
        sf0->secondary_textures.push_back({"_SecondTex", tex_sec1});
        sf1->secondary_textures.push_back({"_SecondTex", tex_sec1});
        sf2->secondary_textures.push_back({"_SecondTex", tex_sec2});

        auto* go = new GameObject();
        go->add_component(new Transform());
        auto* tm = new Tilemap();
        tm->tile_anchor = {0, 0, 0};
        tm->matrices.push_back(Matrix4::identity());
        tm->colors.push_back({1, 1, 1, 1});
        tm->sprites.push_back(sf0);
        auto& st_cell = tm->cell({0, 0, 0}); st_cell.sprite = 0; st_cell.color = 0; st_cell.matrix = 0;

        Tilemap::CellData cd;
        cd.sprite = sf0;
        cd.animated = true;
        cd.anim.sprites = {sf0, sf1, sf2};
        cd.anim.speed = 1.0f;
        tm->set_cell({1, 0, 0}, nullptr, cd);
        go->add_component(tm);
        auto* r = new TilemapRenderer();
        r->set_shared_material(0, mat);
        go->add_component(r);

        player::state.time = 0.0;
        draw_tilemap(nullptr, r, nullptr, 0);
        const uint64_t bufs_f0 = fake.buffers_created;
        const uint64_t writes_f0 = fake.write_buffer_calls;

        // Frame 1: same secondary texture -> in-place patch, 0 anim rebuilds, 0 new buffers.
        player::state.time = 1.0;
        draw_tilemap(nullptr, r, nullptr, 0);
        const TilemapCacheStats st1 = tilemap_cache_stats(r);
        expect(st1.anim_rebuilds == 0 && fake.buffers_created == bufs_f0 && fake.write_buffer_calls == writes_f0 + 1,
               "secondary textures: animated frame with matching secondary texture patches in place without rebuild");

        // Frame 2: secondary texture changes tex_sec1 -> tex_sec2 -> triggers RebuildAnim.
        player::state.time = 2.0;
        draw_tilemap(nullptr, r, nullptr, 0);
        const TilemapCacheStats st2 = tilemap_cache_stats(r);
        expect(st2.anim_rebuilds == 1 && st2.static_uploads == 1,
               "secondary textures: animated frame changing secondary texture rebuilds only the anim layer");

        player::state.time = 0.0;
        retire_object(go);
        retire_object(sf0);
        retire_object(sf1);
        retire_object(sf2);
        flush_graveyard();
    }

    // 3. 16-frame animated tilemap (exceeding old kMaxSnapshotsPerChunk = 12) stays cached with 0 misses on cycle 2.
    {
        set_tilemap_anim_cache_for_test(1);
        set_tilemap_anim_cache_budget_for_test(0);
        std::vector<Sprite*> frames;
        frames.reserve(16);
        for (int i = 0; i < 16; i++) {
            Sprite* sp = make_sized_quad_sprite(tex_main, 0.5f + 0.02f * float(i), 0.5f + 0.02f * float(i));
            sp->secondary_textures.push_back({"_SecondTex", tex_sec1});
            frames.push_back(sp);
        }

        auto* go = new GameObject();
        go->add_component(new Transform());
        auto* tm = new Tilemap();
        tm->tile_anchor = {0, 0, 0};
        tm->matrices.push_back(Matrix4::identity());
        tm->colors.push_back({1, 1, 1, 1});
        Tilemap::CellData cd;
        cd.sprite = frames[0];
        cd.animated = true;
        cd.anim.sprites = frames;
        cd.anim.speed = 1.0f;
        tm->set_cell({0, 0, 0}, nullptr, cd);
        go->add_component(tm);
        auto* r = new TilemapRenderer();
        r->set_shared_material(0, mat);
        go->add_component(r);

        for (int i = 0; i < 16; i++) {
            player::state.time = double(i);
            draw_tilemap(nullptr, r, nullptr, 0);
        }
        const TilemapCacheStats warm = tilemap_cache_stats(r);
        const uint64_t bufs_warm = fake.buffers_created;
        expect(warm.anim_snapshots == 16 && warm.anim_rebuilds == 0,
               "snapshot cache: 16-frame animated chunk caches all 16 snapshots with 0 anim rebuilds");

        for (int i = 16; i < 32; i++) {
            player::state.time = double(i);
            draw_tilemap(nullptr, r, nullptr, 0);
        }
        const TilemapCacheStats after = tilemap_cache_stats(r);
        expect(after.builds == warm.builds && after.anim_uploads == warm.anim_uploads &&
                   fake.buffers_created == bufs_warm,
               "snapshot cache: 16-frame cycle hits cache 100% on second loop with 0 builds/uploads/allocs");

        player::state.time = 0.0;
        retire_object(go);
        for (Sprite* sp : frames) retire_object(sp);
        flush_graveyard();
    }

    retire_object(mat->shader);
    retire_object(mat);
    retire_object(tex_main);
    retire_object(tex_sec1);
    retire_object(tex_sec2);
    flush_graveyard();
    set_device_for_test(nullptr);
    set_tilemap_anim_cache_budget_for_test(0);
    set_tilemap_anim_cache_for_test(-1);
}

void test_cell_index_stress() {
    Tilemap::CellIndex idx;
    idx.reserve(1000);
    const size_t cap_after_reserve = idx.slots.size();
    expect(cap_after_reserve >= 1024 && (cap_after_reserve & (cap_after_reserve - 1)) == 0,
           "CellIndex reserve picks power-of-two capacity");
    for (int32_t i = 0; i < 1000; i++) {
        idx.insert_or_assign(Tilemap::key({i - 500, (i * 7) % 113 - 56, (i % 5) - 2}), uint32_t(i));
    }
    expect(idx.slots.size() == cap_after_reserve, "CellIndex reserve avoids rehash up to reserved count");
    expect(idx.size() == 1000, "CellIndex size matches inserted count");
    for (int32_t i = 0; i < 1000; i++) {
        const uint64_t k = Tilemap::key({i - 500, (i * 7) % 113 - 56, (i % 5) - 2});
        expect(idx.find(k) == uint32_t(i), "CellIndex finds every inserted cell");
    }
    // Overwrite existing keys without growing size.
    for (int32_t i = 0; i < 1000; i += 2) {
        idx.insert_or_assign(Tilemap::key({i - 500, (i * 7) % 113 - 56, (i % 5) - 2}), uint32_t(i + 5000));
    }
    expect(idx.size() == 1000, "CellIndex overwrite keeps size");
    // Backward-shift erase of half the keys must preserve probe chains for every surviving key.
    for (int32_t i = 0; i < 1000; i += 2) {
        const uint64_t k = Tilemap::key({i - 500, (i * 7) % 113 - 56, (i % 5) - 2});
        expect(idx.erase(k), "CellIndex erase returns true for present key");
        expect(!idx.erase(k), "CellIndex erase returns false when already erased");
    }
    expect(idx.size() == 500, "CellIndex size after half erased");
    for (int32_t i = 0; i < 1000; i++) {
        const uint64_t k = Tilemap::key({i - 500, (i * 7) % 113 - 56, (i % 5) - 2});
        const uint32_t want = (i % 2 == 0) ? Tilemap::kNone : uint32_t(i);
        expect(idx.find(k) == want, "CellIndex surviving keys intact after backward-shift erase");
    }
    idx.clear();
    expect(idx.empty() && idx.find(Tilemap::key({1 - 500, 7 - 56, -1})) == Tilemap::kNone, "CellIndex clear empties table");
}

void test_override_geometry_invalidates_tilemap() {
    Scene s = make_scene();
    Scene other = make_scene();

    // Build chunks for both tilemaps.
    tilemap_prepare_view(s.r, view(0, 0), 1, true);
    tilemap_prepare_view(other.r, view(0, 0), 1, true);
    expect(tilemap_cache_stats(s.r).built == 4 && tilemap_cache_stats(s.r).builds == 4,
           "override_geometry tilemap: static chunks built");
    expect(tilemap_cache_stats(other.r).built == 4 && tilemap_cache_stats(other.r).builds == 4,
           "override_geometry tilemap: unrelated chunks built");

    Vector3 before_c{}, before_e{};
    s.r->compute_local_bounds(before_c, before_e);

    // Override static tile sprite to half size [0..8] x [0..8] (rect is 16x16, ppu 16 -> [-0.5..0] local).
    const Vector2 half_v[4] = {{0, 0}, {0, 8}, {8, 8}, {8, 0}};
    const uint16_t quad_t[6] = {0, 1, 2, 0, 2, 3};
    expect(s.sp->override_geometry(half_v, 4, quad_t, 6), "override_geometry on static tile sprite succeeds");
    expect(tilemap_cache_stats(s.r).built == 0, "override_geometry drops affected static tilemap chunks");
    expect(tilemap_cache_stats(other.r).built == 4, "override_geometry preserves unrelated tilemap chunks");

    tilemap_prepare_view(s.r, view(0, 0), 2, true);
    expect(tilemap_cache_stats(s.r).built == 4 && tilemap_cache_stats(s.r).builds == 8,
           "affected static tilemap rebuilds chunks after override_geometry");
    Vector3 after_c{}, after_e{};
    s.r->compute_local_bounds(after_c, after_e);
    expect(after_e.x < before_e.x - 0.1f && after_e.y < before_e.y - 0.1f,
           "rebuilt static tilemap local bounds reflect overridden sprite geometry");

    // Animated tile frame sprite override also invalidates cached animated chunks and snapshots.
    Sprite* f0 = unit_sprite();
    Sprite* f1 = unit_sprite();
    Tilemap::Anim anim;
    anim.sprites = {f0, f1};
    anim.speed = 1.0f;
    s.tm->anims.push_back(anim);
    s.tm->cell({0, 0, 0}).anim = 0;
    s.tm->touch_cell({0, 0, 0});
    tilemap_prepare_view(s.r, view(0, 0), 3, true);
    const uint64_t builds_before_anim = tilemap_cache_stats(s.r).builds;
    expect(tilemap_cache_stats(s.r).built == 4, "animated chunk built before override_geometry");

    expect(f1->override_geometry(half_v, 4, quad_t, 6), "override_geometry on animated frame sprite succeeds");
    expect(tilemap_cache_stats(s.r).built == 0, "override_geometry on animated frame drops affected tilemap chunks");
    tilemap_prepare_view(s.r, view(0, 0), 4, true);
    expect(tilemap_cache_stats(s.r).built == 4 && tilemap_cache_stats(s.r).builds == builds_before_anim + 4,
           "animated tilemap rebuilds chunks after frame sprite override_geometry");

    free_scene(s);
    free_scene(other);
    retire_object(f0);
    retire_object(f1);
}

void test_tilemap_6plane_frustum_and_matrix4() {
    // 1. Matrix4::operator* and Matrix4::mul_affine parity (affine, projective, axis-aligned, negative scale, NaN).
    auto ref_mul = [](const Matrix4& a, const Matrix4& b) {
        Matrix4 o{};
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 4; ++r) {
                float s = 0.0f;
                for (int k = 0; k < 4; ++k) s += a.at(r, k) * b.at(k, c);
                o.at(r, c) = s;
            }
        return o;
    };
    const Matrix4 proj = Matrix4::perspective(60.0f, 16.0f / 9.0f, 0.5f, 100.0f);
    const Matrix4 rot_a = Matrix4::trs({3.5f, -2.25f, 7.0f}, {0.1f, 0.2f, 0.3f, 0.92736185f}, {1.5f, -2.0f, 0.75f});
    const Matrix4 rot_b = Matrix4::trs({-4.0f, 1.25f, -6.5f}, {-0.3f, 0.4f, -0.1f, 0.8602325f}, {0.5f, 2.0f, -1.25f});
    const Matrix4 diag_aff = Matrix4::trs({12.0f, -8.0f, 4.0f}, {0, 0, 0, 1}, {2.0f, -3.0f, 0.5f});

    auto check_mat = [&](const Matrix4& got, const Matrix4& want, const char* msg) {
        bool ok = true;
        for (int i = 0; i < 16; ++i)
            if (std::fabs(got.m[i] - want.m[i]) > 1e-5f) ok = false;
        expect(ok, msg);
    };
    check_mat(proj * rot_a, ref_mul(proj, rot_a), "Matrix4::operator* projective * affine matches reference");
    check_mat(proj.mul_affine(rot_a), ref_mul(proj, rot_a), "Matrix4::mul_affine projective * general affine");
    check_mat(proj.mul_affine(diag_aff), ref_mul(proj, diag_aff), "Matrix4::mul_affine projective * diagonal affine");
    check_mat(rot_a.mul_affine(rot_b), ref_mul(rot_a, rot_b), "Matrix4::mul_affine affine * general affine");
    check_mat(rot_a.mul_affine(diag_aff), ref_mul(rot_a, diag_aff), "Matrix4::mul_affine affine * diagonal affine");
    check_mat(rot_a.mul_affine(proj), ref_mul(rot_a, proj), "Matrix4::mul_affine falls back for projective RHS");

    // 2. Tilemap 6-plane culling: ortho X/Y/Z near/far, perspective frustum, mirrored world, and NaN safety.
    Scene s = make_scene();
    // All 16 chunks span x in [0, 16], y in [0, 16], z = 0.
    // Ortho view shifted wholly past far plane (z = 0 outside [5, 25] in view space -> z_ndc < -1) culls all chunks.
    const Matrix4 far_away = Matrix4::ortho(0.0f, 16.0f, 0.0f, 16.0f, 5.0f, 25.0f);
    expect(tilemap_prepare_view(s.r, far_away, 1, false) == 0,
           "6-plane culling: ortho near/far planes cull tilemap behind near clip");

    // Perspective camera at (8, 8, -10) looking along +Z (view z = -10 in OpenGL camera space where forward is -Z):
    // Matrix4::perspective maps z_view in [-far, -near] to [-1, 1].
    Matrix4 persp_view = Matrix4::identity();
    persp_view.at(0, 3) = -8.0f;
    persp_view.at(1, 3) = -8.0f;
    persp_view.at(2, 3) = -10.0f;  // tilemap at z=0 -> z_view = -10 (in front of eye)
    const Matrix4 persp_in = Matrix4::perspective(60.0f, 1.0f, 1.0f, 50.0f) * persp_view;
    expect(tilemap_prepare_view(s.r, persp_in, 2, false) > 0,
           "6-plane culling: perspective camera sees tilemap in front");

    // Tilemap behind perspective eye (z_view = +10) -> culled cleanly.
    persp_view.at(2, 3) = 10.0f;
    const Matrix4 persp_behind = Matrix4::perspective(60.0f, 1.0f, 1.0f, 50.0f) * persp_view;
    expect(tilemap_prepare_view(s.r, persp_behind, 3, false) == 0,
           "6-plane culling: perspective camera culls tilemap behind eye");

    // Mirrored negative-scale tilemap world matrix still passes frustum culling accurately.
    const Matrix4 mirror = Matrix4::scale(-1.0f, 1.0f, 1.0f);
    expect(tilemap_prepare_view(s.r, Matrix4::ortho(-7.5f, 0.0f, 0.0f, 7.5f, -10.0f, 10.0f) * mirror, 4, false) == 4,
           "6-plane culling: negative-scale mirrored tilemap culls accurately");

    // Non-finite matrix is conservatively treated as visible (never falsely culls).
    Matrix4 nan_m = Matrix4::identity();
    nan_m.at(0, 0) = std::numeric_limits<float>::quiet_NaN();
    expect(tilemap_prepare_view(s.r, nan_m, 5, false) == 16,
           "6-plane culling: non-finite local_to_clip conservatively keeps all chunks visible");

    free_scene(s);
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_rectangle_layout();
    test_isometric_and_hexagon_layouts();
    test_cells_assets_and_bounds();
    test_animation_frames();
    test_chunk_cache();
    test_grid_changes_rebuild();
    test_individual_order();
    test_gpu_cache_and_patch_invariants();
    test_anim_snapshot_cache();
    test_secondary_texture_batching_and_16_frame_cache();
    test_cell_index_stress();
    test_override_geometry_invalidates_tilemap();
    test_tilemap_6plane_frustum_and_matrix4();
    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("tilemap: all tests passed\n");
    return 0;
}
