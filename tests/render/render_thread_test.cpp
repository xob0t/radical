// Unit tests for the threaded graphics command-buffer proxy (runtime/gfx/threaded_device.{h,cpp}):
// - exact command ordering, stack-array capture (VertexAttrib), and payload copy (update_texture/buffer);
// - true frame N / frame N-1 overlap on a background thread;
// - resource lifetime across frame boundaries (destroy while frame N-1 is in flight);
// - mid-frame texture upload isolation between frame N-1 and frame N;
// - read_pixels sync point without present();
// - virtual fences (insert_fence, fence_done, wait_fence, fence_waitable, texture_fence, release_fence);
// - create_texture -> reclaim_memory() re-entrancy and immediate inner destruction;
// - update_buffer / write_buffer validation and injected failures;
// - main-thread affinity for pump_events() and resize() vs worker-thread execution for draw()/present();
// - clean shutdown and post-shutdown resource teardown.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "gfx/device.h"
#include "gfx/threaded_device.h"
#include "test_assert.h"

namespace {

using namespace radical::gfx;
using radical::test::expect;
using radical::test::expect_eq;

class FakeDevice;

class FakeTexture final : public Texture {
public:
    FakeDevice* owner = nullptr;
    int id = 0;
    std::vector<uint8_t> pixels;
    uint64_t last_use = 0;
    bool alive_magic = true;
    ~FakeTexture() override;
};

class FakeBuffer final : public Buffer {
public:
    FakeDevice* owner = nullptr;
    int id = 0;
    std::vector<uint8_t> bytes;
    bool alive_magic = true;
    ~FakeBuffer() override;
};

class FakeProgram final : public Program {
public:
    FakeDevice* owner = nullptr;
    int id = 0;
    bool alive_magic = true;
    ~FakeProgram() override;
};

class FakeDevice final : public Device {
public:
    std::thread::id main_tid = std::this_thread::get_id();
    int bb_w = 960, bb_h = 544;
    int next_id = 1;

    std::atomic<int> live_textures{0};
    std::atomic<int> live_buffers{0};
    std::atomic<int> live_programs{0};
    std::atomic<int> bad_lifetimes{0};

    std::atomic<int> present_delay_ms{0};
    std::atomic<bool> in_present{false};
    std::atomic<bool> block_present{false};
    std::atomic<int> draws_executed{0};
    std::atomic<int> presents_executed{0};
    std::atomic<int> worker_draws{0};
    std::atomic<int> main_pumps{0};
    std::atomic<int> main_resizes{0};

    std::mutex log_mu;
    std::vector<std::string> events;
    std::vector<uint8_t> draw_tex_first_bytes;
    std::vector<uint32_t> draw_cb_first_u32;
    std::vector<uint8_t> draw_attrib_dims;
    std::vector<uint8_t> draw_vb_first_bytes;

    FakeTexture* cur_color = nullptr;
    FakeTexture* cur_depth = nullptr;
    FakeTexture* bound_tex[2][16] = {};
    std::vector<uint8_t> cb[2][16];
    uint64_t next_fence = 2;
    uint64_t completed_fence = 1;
    bool auto_complete_fences = true;
    bool fail_next_create_until_reclaim = false;

    void log_event(const std::string& e) {
        std::lock_guard<std::mutex> lock(log_mu);
        events.push_back(e);
    }

    std::unique_ptr<Texture> create_texture(const TextureDesc& desc, const void* data, size_t pitch) override {
        if (fail_next_create_until_reclaim) {
            fail_next_create_until_reclaim = false;
            const size_t freed = reclaim_memory(image_size(desc.format, desc.width, desc.height));
            if (freed == 0) return nullptr;
        }
        auto t = std::make_unique<FakeTexture>();
        t->owner = this;
        t->id = next_id++;
        t->desc = desc;
        const size_t sz = image_size(desc.format, std::max(1, desc.width), std::max(1, desc.height));
        t->pixels.assign(sz, 0);
        if (data && sz) {
            const size_t rp = row_pitch(desc.format, std::max(1, desc.width));
            const size_t in_p = pitch ? pitch : rp;
            const int rows = is_block(desc.format) ? (desc.height + 3) / 4 : desc.height;
            for (int r = 0; r < rows; r++) {
                std::memcpy(t->pixels.data() + size_t(r) * rp, static_cast<const uint8_t*>(data) + size_t(r) * in_p, rp);
            }
        }
        live_textures.fetch_add(1, std::memory_order_relaxed);
        log_event("create_tex:" + std::to_string(t->id));
        return t;
    }

    void update_texture(Texture* tex, int mip, const void* data, size_t pitch) override {
        auto* t = static_cast<FakeTexture*>(tex);
        if (!t || !t->alive_magic) {
            bad_lifetimes++;
            return;
        }
        if (mip == 0 && data && !t->pixels.empty()) {
            const size_t rp = row_pitch(t->desc.format, std::max(1, t->desc.width));
            const size_t in_p = pitch ? pitch : rp;
            const int rows = is_block(t->desc.format) ? (t->desc.height + 3) / 4 : t->desc.height;
            for (int r = 0; r < rows; r++) {
                std::memcpy(t->pixels.data() + size_t(r) * rp, static_cast<const uint8_t*>(data) + size_t(r) * in_p, rp);
            }
        }
        log_event("update_tex:" + std::to_string(t->id));
    }

    void generate_mips(Texture* tex) override {
        auto* t = static_cast<FakeTexture*>(tex);
        if (!t || !t->alive_magic) bad_lifetimes++;
    }

    std::unique_ptr<Buffer> create_buffer(BufferKind kind, size_t size, const void* data, BufferUsage usage) override {
        auto b = std::make_unique<FakeBuffer>();
        b->owner = this;
        b->id = next_id++;
        b->kind = kind;
        b->usage = usage;
        b->size = (size + 15) & ~size_t(15);
        if (!b->size) b->size = 16;
        b->bytes.assign(b->size, 0);
        if (data && size) std::memcpy(b->bytes.data(), data, size);
        live_buffers.fetch_add(1, std::memory_order_relaxed);
        counters().buffers_created++;
        counters().buffers_live[int(kind)]++;
        counters().buffer_bytes_live[int(kind)] += int64_t(b->size);
        return b;
    }

    bool update_buffer(Buffer* buf, const void* data, size_t size) override {
        auto* b = static_cast<FakeBuffer*>(buf);
        if (!b || !b->alive_magic) {
            bad_lifetimes++;
            return false;
        }
        if (!data || !size || size > b->size) return false;
        std::memcpy(b->bytes.data(), data, size);
        counters().buffer_writes++;
        counters().buffer_write_bytes += size;
        return true;
    }

    bool write_buffer(Buffer* buf, size_t offset, const void* data, size_t size) override {
        auto* b = static_cast<FakeBuffer*>(buf);
        if (!b || !b->alive_magic) {
            bad_lifetimes++;
            return false;
        }
        if (!data || !size || offset >= b->size || size > b->size - offset) return false;
        std::memcpy(b->bytes.data() + offset, data, size);
        counters().buffer_writes++;
        counters().buffer_write_bytes += size;
        return true;
    }

    uint64_t insert_fence() override {
        const uint64_t f = next_fence++;
        if (auto_complete_fences) completed_fence = f;
        return f;
    }
    bool fence_done(uint64_t fence) override { return fence <= completed_fence; }
    bool wait_fence(uint64_t fence) override {
        if (fence > completed_fence) completed_fence = fence;
        return true;
    }
    uint64_t release_fence(Texture* t) override {
        auto* ft = static_cast<FakeTexture*>(t);
        if (ft) {
            for (int s = 0; s < 2; s++)
                for (int i = 0; i < 16; i++)
                    if (bound_tex[s][i] == ft) bound_tex[s][i] = nullptr;
        }
        return ft && ft->last_use ? ft->last_use : insert_fence();
    }
    uint64_t texture_fence(const Texture* t) override {
        auto* ft = static_cast<const FakeTexture*>(t);
        return ft ? ft->last_use : 0;
    }
    bool fence_waitable(uint64_t) override { return true; }

    std::unique_ptr<Program> create_program(Stage stage, const void*, size_t, const ProgramLayout*) override {
        auto p = std::make_unique<FakeProgram>();
        p->owner = this;
        p->id = next_id++;
        p->stage = stage;
        live_programs.fetch_add(1, std::memory_order_relaxed);
        return p;
    }

    void set_render_target(Texture* color, Texture* depth) override {
        cur_color = static_cast<FakeTexture*>(color);
        cur_depth = static_cast<FakeTexture*>(depth);
    }
    void target_size(int& width, int& height) const override {
        if (cur_color) {
            width = cur_color->desc.width;
            height = cur_color->desc.height;
        } else {
            width = bb_w;
            height = bb_h;
        }
    }
    void set_viewport(const Viewport&) override {}
    void set_scissor(const Viewport&) override {}
    void clear(bool color, const float rgba[4], bool, float, bool, uint8_t) override {
        if (color && cur_color && cur_color->pixels.size() >= 4) {
            const uint8_t r = uint8_t(rgba[0] * 255.0f + 0.5f);
            const uint8_t g = uint8_t(rgba[1] * 255.0f + 0.5f);
            const uint8_t b = uint8_t(rgba[2] * 255.0f + 0.5f);
            const uint8_t a = uint8_t(rgba[3] * 255.0f + 0.5f);
            for (size_t i = 0; i + 3 < cur_color->pixels.size(); i += 4) {
                cur_color->pixels[i + 0] = r;
                cur_color->pixels[i + 1] = g;
                cur_color->pixels[i + 2] = b;
                cur_color->pixels[i + 3] = a;
            }
        }
        log_event("clear");
    }
    void set_constants(Stage stage, int slot, const void* data, size_t size) override {
        if (slot < 0 || slot >= 16) return;
        cb[int(stage)][slot].assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
        counters().cb_uploads++;
    }
    void set_texture(Stage stage, int slot, Texture* t) override {
        if (slot < 0 || slot >= 16) return;
        bound_tex[int(stage)][slot] = static_cast<FakeTexture*>(t);
    }
    void set_sampler(Stage, int, const Sampler&) override {}

    void draw(const DrawCall& call) override {
        auto* vs = static_cast<FakeProgram*>(call.vs);
        auto* ps = static_cast<FakeProgram*>(call.ps);
        if (!vs || !vs->alive_magic || !ps || !ps->alive_magic) bad_lifetimes++;
        uint8_t vb_byte = 0;
        for (int i = 0; i < call.stream_count; i++) {
            auto* vb = static_cast<FakeBuffer*>(call.streams[i].buffer);
            if (!vb || !vb->alive_magic) bad_lifetimes++;
            else if (i == 0 && call.streams[i].offset < vb->bytes.size()) vb_byte = vb->bytes[call.streams[i].offset];
        }
        if (call.index_buffer) {
            auto* ib = static_cast<FakeBuffer*>(call.index_buffer);
            if (!ib->alive_magic) bad_lifetimes++;
        }
        FakeTexture* sampled = bound_tex[int(Stage::Fragment)][0];
        if (sampled && !sampled->alive_magic) bad_lifetimes++;
        if (sampled) sampled->last_use = next_fence;
        if (cur_color) cur_color->last_use = next_fence;

        uint8_t tex_b = (sampled && !sampled->pixels.empty()) ? sampled->pixels[0] : 0;
        uint32_t cb_v = 0;
        if (cb[int(Stage::Vertex)][0].size() >= 4) std::memcpy(&cb_v, cb[int(Stage::Vertex)][0].data(), 4);
        uint8_t dim = (call.attribs && call.attrib_count > 0) ? call.attribs[0].dim : 0;
        {
            std::lock_guard<std::mutex> lock(log_mu);
            draw_tex_first_bytes.push_back(tex_b);
            draw_cb_first_u32.push_back(cb_v);
            draw_attrib_dims.push_back(dim);
            draw_vb_first_bytes.push_back(vb_byte);
        }
        if (cur_color && cur_color->pixels.size() >= 4) {
            cur_color->pixels[0] = tex_b;
            cur_color->pixels[1] = vb_byte;
            cur_color->pixels[2] = uint8_t(cb_v & 0xffu);
            cur_color->pixels[3] = 255;
        }
        if (std::this_thread::get_id() != main_tid) worker_draws.fetch_add(1, std::memory_order_relaxed);
        draws_executed.fetch_add(1, std::memory_order_relaxed);
        counters().draws++;
        log_event("draw:" + std::to_string(tex_b));
    }

    void backbuffer_size(int& width, int& height) const override {
        width = bb_w;
        height = bb_h;
    }
    void resize(int width, int height) override {
        if (std::this_thread::get_id() == main_tid) main_resizes.fetch_add(1, std::memory_order_relaxed);
        bb_w = width;
        bb_h = height;
    }
    void present(int) override {
        in_present.store(true, std::memory_order_release);
        const int ms = present_delay_ms.load(std::memory_order_acquire);
        if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        while (block_present.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        in_present.store(false, std::memory_order_release);
        presents_executed.fetch_add(1, std::memory_order_relaxed);
        log_event("present");
    }
    bool pump_events() override {
        if (std::this_thread::get_id() == main_tid) main_pumps.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    bool read_pixels(Texture* tex, int x, int y, int width, int height, std::vector<uint8_t>& rgba) override {
        auto* t = static_cast<FakeTexture*>(tex);
        if (!t || !t->alive_magic || x != 0 || y != 0 || width != t->desc.width || height != t->desc.height) return false;
        rgba = t->pixels;
        log_event("read_pixels");
        return true;
    }
    void copy_texture(Texture* src, Texture* dst) override {
        auto* s = static_cast<FakeTexture*>(src);
        auto* d = static_cast<FakeTexture*>(dst);
        if (!s || !d || !s->alive_magic || !d->alive_magic) {
            bad_lifetimes++;
            return;
        }
        d->pixels = s->pixels;
    }
    bool grabs() const override { return true; }
    bool gpu_timings_are_cpu_submit() const override { return true; }
    bool copy_backbuffer(Texture* dst) override {
        auto* d = static_cast<FakeTexture*>(dst);
        if (!d || !d->alive_magic) {
            bad_lifetimes++;
            return false;
        }
        return d->desc.width == bb_w && d->desc.height == bb_h && d->desc.format == Format::RGBA8;
    }
};

FakeTexture::~FakeTexture() {
    alive_magic = false;
    if (owner) {
        owner->live_textures.fetch_sub(1, std::memory_order_relaxed);
        owner->log_event("destroy_tex:" + std::to_string(id));
    }
}

FakeBuffer::~FakeBuffer() {
    alive_magic = false;
    if (owner) {
        owner->live_buffers.fetch_sub(1, std::memory_order_relaxed);
        counters().buffers_live[int(kind)]--;
        counters().buffer_bytes_live[int(kind)] -= int64_t(size);
    }
}

FakeProgram::~FakeProgram() {
    alive_magic = false;
    if (owner) owner->live_programs.fetch_sub(1, std::memory_order_relaxed);
}

DrawCall make_draw(Program* vs, Program* ps, Buffer* vb, VertexAttrib* attribs, int na) {
    DrawCall c;
    c.vs = vs;
    c.ps = ps;
    c.attribs = attribs;
    c.attrib_count = na;
    c.streams[0] = {vb, 16, 0};
    c.stream_count = 1;
    c.index_count = 3;
    return c;
}

}  // namespace

int main() {
    FakeDevice fake;
    ThreadedDevice dev(&fake);
    expect(dev.running(), "render thread started");

    // 1. Thread affinity for pump_events and resize.
    expect(dev.pump_events(), "pump_events returns true");
    expect_eq(fake.main_pumps.load(), 1, "pump_events runs on main thread");
    dev.resize(1280, 720);
    expect_eq(fake.main_resizes.load(), 1, "resize runs on main thread");
    int bw = 0, bh = 0;
    dev.backbuffer_size(bw, bh);
    expect(bw == 1280 && bh == 720, "backbuffer_size updated after resize");

    // 2. Command ordering, stack VertexAttrib capture, constant-buffer dedup, and read_pixels sync.
    {
        TextureDesc rtd;
        rtd.width = 4;
        rtd.height = 4;
        rtd.format = Format::RGBA8;
        rtd.render_target = true;
        auto rt = dev.create_texture(rtd, nullptr, 0);

        uint8_t px1[4 * 4 * 4];
        std::memset(px1, 0x33, sizeof px1);
        TextureDesc td;
        td.width = 4;
        td.height = 4;
        td.format = Format::RGBA8;
        auto tex = dev.create_texture(td, px1, 0);
        auto vs = dev.create_program(Stage::Vertex, nullptr, 0, nullptr);
        auto ps = dev.create_program(Stage::Fragment, nullptr, 0, nullptr);
        auto vb = dev.create_buffer(BufferKind::Vertex, 64, nullptr, BufferUsage::Static);

        uint8_t vdata[16];
        std::memset(vdata, 0x77, sizeof vdata);
        expect(dev.write_buffer(vb.get(), 0, vdata, sizeof vdata), "write_buffer valid");
        std::memset(vdata, 0x00, sizeof vdata);  // overwrite source immediately

        dev.set_render_target(rt.get(), nullptr);
        int tw = 0, th = 0;
        dev.target_size(tw, th);
        expect(tw == 4 && th == 4, "target_size reflects bound RT");

        const float clear_col[4] = {0, 0, 0, 1};
        dev.clear(true, clear_col, false, 0, false, 0);
        const uint64_t cb0 = counters().cb_uploads;
        uint32_t cb_val = 0x55;
        dev.set_constants(Stage::Vertex, 0, &cb_val, sizeof cb_val);
        dev.set_constants(Stage::Vertex, 0, &cb_val, sizeof cb_val);  // identical: deduped
        dev.set_texture(Stage::Fragment, 0, tex.get());
        expect(dev.texture_bound(tex.get()), "texture_bound reflects set_texture");

        VertexAttrib stack_attr{};
        stack_attr.semantic = Semantic::Position;
        stack_attr.dim = 3;
        dev.draw(make_draw(vs.get(), ps.get(), vb.get(), &stack_attr, 1));
        stack_attr.dim = 1;  // mutate stack array immediately after draw()

        // read_pixels without present() must flush and return the exact drawn pixel.
        std::vector<uint8_t> rgba;
        expect(dev.read_pixels(rt.get(), 0, 0, 4, 4, rgba), "read_pixels succeeds without present");
        expect(rgba.size() == 64 && rgba[0] == 0x33 && rgba[1] == 0x77 && rgba[2] == 0x55 && rgba[3] == 255,
               "read_pixels sees exact drawn result from copied payloads");
        expect_eq(fake.worker_draws.load(), 1, "draw executed on render thread");
        expect_eq(counters().cb_uploads, cb0 + 1, "identical consecutive set_constants was deduplicated");
        expect(fake.draw_attrib_dims.size() == 1 && fake.draw_attrib_dims[0] == 3,
               "stack VertexAttrib array was captured by value");
        dev.set_render_target(nullptr, nullptr);
    }

    // 3. True frame overlap + resource destruction while frame N-1 is in flight + mid-frame update_texture.
    {
        TextureDesc td;
        td.width = 4;
        td.height = 4;
        td.format = Format::RGBA8;
        uint8_t pxA[64], pxB[64], pxUpd[64];
        std::memset(pxA, 0x11, sizeof pxA);
        std::memset(pxB, 0x44, sizeof pxB);
        std::memset(pxUpd, 0x22, sizeof pxUpd);
        auto ephemeral_tex = dev.create_texture(td, pxA, 0);
        auto updated_tex = dev.create_texture(td, pxB, 0);
        auto ephemeral_vb = dev.create_buffer(BufferKind::Vertex, 64, pxA, BufferUsage::Dynamic);
        auto ephemeral_vs = dev.create_program(Stage::Vertex, nullptr, 0, nullptr);
        auto ephemeral_ps = dev.create_program(Stage::Fragment, nullptr, 0, nullptr);
        auto keep_vs = dev.create_program(Stage::Vertex, nullptr, 0, nullptr);
        auto keep_ps = dev.create_program(Stage::Fragment, nullptr, 0, nullptr);
        auto keep_vb = dev.create_buffer(BufferKind::Vertex, 64, pxB, BufferUsage::Static);

        // Hold frame N-1 in present() so we prove frame N records concurrently on the main thread.
        fake.block_present.store(true, std::memory_order_release);
        VertexAttrib attr{};
        attr.dim = 4;
        dev.set_texture(Stage::Fragment, 0, ephemeral_tex.get());
        dev.draw(make_draw(ephemeral_vs.get(), ephemeral_ps.get(), ephemeral_vb.get(), &attr, 1));
        dev.set_texture(Stage::Fragment, 0, updated_tex.get());
        dev.draw(make_draw(keep_vs.get(), keep_ps.get(), keep_vb.get(), &attr, 1));
        dev.present(0);  // submits frame N-1; returns immediately!

        // Wait until render thread actually enters present() for frame N-1.
        for (int i = 0; i < 500 && !fake.in_present.load(std::memory_order_acquire); i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        expect(fake.in_present.load(std::memory_order_acquire), "frame N-1 is running on render thread while main runs frame N");

        // While frame N-1 is STILL in flight:
        // - destroy ephemeral resources;
        // - upload new pixels to updated_tex and overwrite source buffer immediately;
        // - record frame N's draw!
        ephemeral_tex.reset();
        ephemeral_vb.reset();
        ephemeral_vs.reset();
        ephemeral_ps.reset();
        expect(fake.live_textures.load() >= 2, "destroyed texture stays alive until frame N executes");

        dev.update_texture(updated_tex.get(), 0, pxUpd, 0);
        std::memset(pxUpd, 0xff, sizeof pxUpd);  // overwrite caller buffer immediately
        dev.set_texture(Stage::Fragment, 0, updated_tex.get());
        dev.draw(make_draw(keep_vs.get(), keep_ps.get(), keep_vb.get(), &attr, 1));

        // Release frame N-1 from present(), then present frame N and flush.
        fake.block_present.store(false, std::memory_order_release);
        dev.present(0);
        dev.flush_sync();

        expect_eq(fake.bad_lifetimes.load(), 0, "zero use-after-free across frame boundary");
        // Draws recorded: [0]=0x33 (test 2), [1]=0x11 (ephemeral in N-1), [2]=0x44 (updated in N-1), [3]=0x22 (updated in N).
        expect(fake.draw_tex_first_bytes.size() == 4 && fake.draw_tex_first_bytes[1] == 0x11 &&
                   fake.draw_tex_first_bytes[2] == 0x44 && fake.draw_tex_first_bytes[3] == 0x22,
               "frame N-1 sampled old texels and frame N sampled updated texels");
    }

    // 4. Fences (ordering, unsubmitted polling loop, texture_fence, release_fence).
    {
        const uint64_t f1 = dev.insert_fence();
        const uint64_t f2 = dev.insert_fence();
        expect(f1 >= 2 && f1 < f2, "virtual fences are >= 2 and strictly increasing");
        bool f2_done = false;
        for (int i = 0; i < 500 && !f2_done; i++) {
            f2_done = dev.fence_done(f2);
            if (!f2_done) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        expect(f2_done && dev.fence_done(f1), "polled unsubmitted fences complete in order without present()");
    }

    // 5. create_texture -> reclaim_memory() re-entrancy with immediate inner texture destruction.
    {
        TextureDesc td;
        td.width = 8;
        td.height = 8;
        td.format = Format::RGBA8;
        auto victim = dev.create_texture(td, nullptr, 0);
        auto vs = dev.create_program(Stage::Vertex, nullptr, 0, nullptr);
        auto ps = dev.create_program(Stage::Fragment, nullptr, 0, nullptr);
        auto vb = dev.create_buffer(BufferKind::Vertex, 64, nullptr, BufferUsage::Static);
        VertexAttrib attr{};
        dev.set_texture(Stage::Fragment, 0, victim.get());
        dev.draw(make_draw(vs.get(), ps.get(), vb.get(), &attr, 1));
        dev.present(0);

        bool reclaimed_ok = false;
        set_reclaim_handler([&](size_t) -> size_t {
            const uint64_t tf = dev.texture_fence(victim.get());
            const bool waitable = !tf || dev.fence_done(tf) || dev.fence_waitable(tf);
            const uint64_t rf = dev.release_fence(victim.get());
            const int before = fake.live_textures.load();
            victim.reset();  // must destroy inner immediately during reclaim, not defer!
            const int after = fake.live_textures.load();
            const bool waited = dev.wait_fence(rf);
            reclaimed_ok = waitable && waited && (after == before - 1);
            return reclaimed_ok ? 256 : 0;
        });

        fake.fail_next_create_until_reclaim = true;
        auto created = dev.create_texture(td, nullptr, 0);
        set_reclaim_handler(nullptr);
        expect(reclaimed_ok && created != nullptr, "create_texture reclaim_memory re-entrancy destroys inner immediately");
    }

    // 6. update_buffer / write_buffer validation and injected failure handling.
    {
        auto b = dev.create_buffer(BufferKind::Vertex, 32, nullptr, BufferUsage::Dynamic);
        uint8_t ok_data[16] = {};
        uint8_t big_data[64] = {};
        expect(!dev.update_buffer(nullptr, ok_data, 16), "update_buffer rejects null buffer");
        expect(!dev.update_buffer(b.get(), nullptr, 16), "update_buffer rejects null data");
        expect(!dev.update_buffer(b.get(), ok_data, 0), "update_buffer rejects zero size");
        expect(!dev.update_buffer(b.get(), big_data, sizeof big_data), "update_buffer rejects oversized data");
        inject_buffer_update_failures(1);
        expect(!dev.update_buffer(b.get(), ok_data, 16), "update_buffer honors injected failure");
        inject_buffer_update_failures(0);
        expect(dev.update_buffer(b.get(), ok_data, 16), "update_buffer succeeds after injected failure");
        expect(!dev.write_buffer(b.get(), b->size, ok_data, 16), "write_buffer rejects out-of-range offset");
        expect(dev.write_buffer(b.get(), 0, ok_data, 16), "write_buffer succeeds at offset 0 on Dynamic buffer");
        expect(dev.gpu_timings_are_cpu_submit(), "gpu_timings_are_cpu_submit forwards inner backend flag");
    }

    // 7. Clean shutdown and post-shutdown resource destruction.
    TextureDesc td;
    td.width = 2;
    td.height = 2;
    td.format = Format::RGBA8;
    auto post_shutdown_tex = dev.create_texture(td, nullptr, 0);
    dev.shutdown();
    expect(!dev.running(), "render thread stopped cleanly on shutdown()");
    post_shutdown_tex.reset();
    expect_eq(fake.live_textures.load(), 0, "all fake textures freed cleanly");
    expect_eq(fake.live_buffers.load(), 0, "all fake buffers freed cleanly");
    expect_eq(fake.live_programs.load(), 0, "all fake programs freed cleanly");
    expect_eq(fake.bad_lifetimes.load(), 0, "zero lifetime errors across entire suite");
    return radical::test::summary("render_thread");
}
