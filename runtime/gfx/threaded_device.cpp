// Threaded graphics command-buffer proxy (see threaded_device.h).
#include "gfx/threaded_device.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "core/log.h"
#include "core/platform.h"

namespace radical::gfx {

namespace {

enum class Op : uint32_t {
    SetRenderTarget = 1,
    SetViewport,
    SetScissor,
    Clear,
    SetConstants,
    SetTexture,
    SetSampler,
    Draw,
    UpdateBuffer,
    WriteBuffer,
    UpdateTexture,
    GenerateMips,
    CopyTexture,
    CopyBackbuffer,
    InsertFence,
    ReleaseFence,
    DestroyTexture,
    DestroyBuffer,
    DestroyProgram,
    Present,
    GpuFrameBegin,
    GpuStageBegin,
    GpuStageEnd,
    GpuFrameEnd,
};

struct SetRenderTargetCmd {
    Texture* color;
    Texture* depth;
};

struct ClearCmd {
    bool color;
    bool depth;
    bool stencil;
    uint8_t s;
    float rgba[4];
    float z;
};

struct SetConstantsCmd {
    Stage stage;
    int slot;
    size_t data_off;
    size_t size;
};

struct SetTextureCmd {
    Stage stage;
    int slot;
    Texture* tex;
};

struct SetSamplerCmd {
    Stage stage;
    int slot;
    Sampler sampler;
};

struct DrawHeaderCmd {
    Program* vs;
    Program* ps;
    PipelineState state;
    Buffer* index_buffer;
    uint32_t index_count;
    uint32_t first_index;
    int32_t base_vertex;
    Topology topology;
    uint8_t index32;
    uint8_t attrib_count;
    uint8_t stream_count;
};

struct UpdateBufferCmd {
    Buffer* buf;
    size_t data_off;
    size_t size;
};

struct WriteBufferCmd {
    Buffer* buf;
    size_t offset;
    size_t data_off;
    size_t size;
};

struct UpdateTextureCmd {
    Texture* tex;
    int mip;
    size_t pitch;
    size_t payload_idx;
};

struct CopyTextureCmd {
    Texture* src;
    Texture* dst;
};

struct ReleaseFenceCmd {
    Texture* tex;
    uint64_t vf;
};

struct SyncScope {
    bool& flag;
    bool prev;
    explicit SyncScope(bool& f) : flag(f), prev(f) { flag = true; }
    ~SyncScope() { flag = prev; }
};

template <class T>
bool read_pod(const std::vector<uint8_t>& buf, size_t& pos, T& out) {
    if (pos + sizeof(T) > buf.size()) return false;
    std::memcpy(&out, buf.data() + pos, sizeof(T));
    pos += sizeof(T);
    return true;
}

constexpr size_t kMaxSteadyCmdBytes = size_t(512) << 10;
constexpr size_t kMaxSteadyDataBytes = size_t(2) << 20;

}  // namespace

class ThreadedDevice::ProxyTexture final : public Texture {
public:
    ThreadedDevice* owner = nullptr;
    Texture* inner = nullptr;
    size_t mem_bytes = 0;
    uint64_t last_use_frame = 0;

    ~ProxyTexture() override {
        if (owner) owner->on_destroy_texture(this);
        else delete inner;
    }
};

class ThreadedDevice::ProxyBuffer final : public Buffer {
public:
    ThreadedDevice* owner = nullptr;
    Buffer* inner = nullptr;

    ~ProxyBuffer() override {
        if (owner) owner->on_destroy_buffer(this);
        else delete inner;
    }
};

class ThreadedDevice::ProxyProgram final : public Program {
public:
    ThreadedDevice* owner = nullptr;
    Program* inner = nullptr;

    ~ProxyProgram() override {
        if (owner) owner->on_destroy_program(this);
        else delete inner;
    }
};

void ThreadedDevice::CommandBuffer::clear_after_exec() {
    cmds.clear();
    if (cmds.capacity() > kMaxSteadyCmdBytes) std::vector<uint8_t>().swap(cmds);
    data.clear();
    if (data.capacity() > kMaxSteadyDataBytes) std::vector<uint8_t>().swap(data);
    if (!large_payloads.empty()) std::vector<std::vector<uint8_t>>().swap(large_payloads);
    has_present = false;
}

ThreadedDevice::ThreadedDevice(Device* inner) : inner_(inner) {
    inner_->backbuffer_size(bb_w_, bb_h_);
    target_w_ = bb_w_;
    target_h_ = bb_h_;
    max_texture_side_ = inner_->max_texture_side();
    hdr_targets_ = inner_->hdr_targets();
    gpu_profiling_ = inner_->gpu_profiling();
    gpu_timings_are_cpu_submit_ = inner_->gpu_timings_are_cpu_submit();
    counters_snap_ = counters();
    bufs_[0].frame_id = rec_frame_id_;
    thread_running_ = thread_.start("radical_render", [this] { worker_loop(); });
    if (!thread_running_) {
        RWARN("gfx", "render thread could not be started; falling back to synchronous submission");
    }
}

ThreadedDevice::~ThreadedDevice() { shutdown(); }

void ThreadedDevice::emit_bytes(const void* src, size_t n) {
    auto& cmds = rec().cmds;
    const size_t at = cmds.size();
    cmds.resize(at + n);
    std::memcpy(cmds.data() + at, src, n);
}

size_t ThreadedDevice::alloc_data(const void* src, size_t n) {
    auto& data = rec().data;
    const size_t aligned = (data.size() + 15) & ~size_t(15);
    data.resize(aligned + n);
    if (n && src) std::memcpy(data.data() + aligned, src, n);
    return aligned;
}

void ThreadedDevice::refresh_target_size() {
    if (cur_color_) {
        target_w_ = cur_color_->desc.width;
        target_h_ = cur_color_->desc.height;
    } else if (cur_depth_) {
        target_w_ = cur_depth_->desc.width;
        target_h_ = cur_depth_->desc.height;
    } else {
        target_w_ = bb_w_;
        target_h_ = bb_h_;
    }
}

void ThreadedDevice::invalidate_cb_shadow() {
    for (int s = 0; s < 2; s++)
        for (int i = 0; i < 16; i++) shadow_cb_valid_[s][i] = false;
}

void ThreadedDevice::mark_bound_used() {
    if (cur_color_) cur_color_->last_use_frame = rec_frame_id_;
    if (cur_depth_) cur_depth_->last_use_frame = rec_frame_id_;
    for (int s = 0; s < 2; s++)
        for (int i = 0; i < 16; i++)
            if (bound_tex_[s][i]) bound_tex_[s][i]->last_use_frame = rec_frame_id_;
}

void ThreadedDevice::on_destroy_texture(ProxyTexture* t) {
    if (cur_color_ == t) cur_color_ = nullptr;
    if (cur_depth_ == t) cur_depth_ = nullptr;
    refresh_target_size();
    for (int s = 0; s < 2; s++)
        for (int i = 0; i < 16; i++)
            if (bound_tex_[s][i] == t) bound_tex_[s][i] = nullptr;
    Texture* raw = t->inner;
    t->inner = nullptr;
    if (!raw) return;
    if (in_sync_on_main_ || !thread_running_) {
        delete raw;
        return;
    }
    emit_pod(Op::DestroyTexture);
    emit_pod(raw);
}

void ThreadedDevice::on_destroy_buffer(ProxyBuffer* b) {
    Buffer* raw = b->inner;
    b->inner = nullptr;
    if (!raw) return;
    if (in_sync_on_main_ || !thread_running_) {
        delete raw;
        std::lock_guard<std::mutex> lock(state_mu_);
        counters_snap_ = counters();
        return;
    }
    emit_pod(Op::DestroyBuffer);
    emit_pod(raw);
}

void ThreadedDevice::on_destroy_program(ProxyProgram* p) {
    Program* raw = p->inner;
    p->inner = nullptr;
    if (!raw) return;
    if (in_sync_on_main_ || !thread_running_) {
        delete raw;
        return;
    }
    emit_pod(Op::DestroyProgram);
    emit_pod(raw);
}

void ThreadedDevice::wait_for_render_thread() {
    if (!in_flight_.load(std::memory_order_acquire)) return;
    const double t0 = platform::now();
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            if (!in_flight_locked_) break;
        }
        main_wake_.wait();
    }
    main_wait_seconds_ += platform::now() - t0;
}

void ThreadedDevice::submit_rec(bool is_present) {
    CommandBuffer& cb = rec();
    cb.frame_id = rec_frame_id_;
    cb.has_present = is_present;

    const uint64_t end_vf = next_vf_++;
    emit_pod(Op::InsertFence);
    emit_pod(end_vf);

    peak_cmd_bytes_ = std::max(peak_cmd_bytes_, cb.cmds.size());
    peak_data_bytes_ = std::max(peak_data_bytes_, cb.data.size());

    // Wait for the previous frame (in the other slot) before handing this slot over.
    wait_for_render_thread();

    frame_end_vf_[rec_frame_id_] = end_vf;
    const uint64_t done = done_vf_.load(std::memory_order_acquire);
    if (frame_end_vf_.size() > 64) {
        for (auto it = frame_end_vf_.begin(); it != frame_end_vf_.end();) {
            if (it->second <= done) it = frame_end_vf_.erase(it);
            else ++it;
        }
    }

    submitted_vf_.store(end_vf, std::memory_order_release);
    if (is_present) {
        presented_vf_.store(end_vf, std::memory_order_release);
        frames_submitted_++;
    }

    const int submit_idx = rec_idx_;
    rec_idx_ = 1 - rec_idx_;
    rec_frame_id_++;
    bufs_[rec_idx_].frame_id = rec_frame_id_;

    {
        std::lock_guard<std::mutex> lock(state_mu_);
        work_idx_ = submit_idx;
        in_flight_locked_ = true;
        in_flight_.store(true, std::memory_order_release);
    }
    rt_wake_.notify();
}

void ThreadedDevice::flush_sync_reason(uint64_t* counter) {
    if (!thread_running_ || in_sync_on_main_) return;
    if (counter) (*counter)++;
    if (!rec().empty()) submit_rec(false);
    wait_for_render_thread();
}

void ThreadedDevice::flush_sync() { flush_sync_reason(&sync_other_); }

void ThreadedDevice::shutdown() {
    if (!thread_running_) return;
    flush_sync_reason(nullptr);
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        stop_ = true;
    }
    rt_wake_.notify();
    thread_.join();
    thread_running_ = false;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        counters_snap_ = counters();
    }
    if (!stats_logged_ && frames_submitted_ > 0) {
        stats_logged_ = true;
        const RenderThreadStats s = render_thread_stats();
        const double inv = s.frames ? 1000.0 / double(s.frames) : 0.0;
        const uint64_t sync_total = s.sync_create + s.sync_readback + s.sync_fence + s.sync_resize + s.sync_other;
        RLOG("gfx",
             "render thread: %llu frames, rt_busy %.1f ms (%.2f ms/f), main_wait %.1f ms (%.2f ms/f), "
             "sync_flushes %llu (create %llu, readback %llu, fence %llu, resize %llu, other %llu), "
             "peak_cmd %zu KiB, peak_data %zu KiB",
             (unsigned long long)s.frames, s.rt_busy_seconds * 1000.0, s.rt_busy_seconds * inv,
             s.main_wait_seconds * 1000.0, s.main_wait_seconds * inv, (unsigned long long)sync_total,
             (unsigned long long)s.sync_create, (unsigned long long)s.sync_readback, (unsigned long long)s.sync_fence,
             (unsigned long long)s.sync_resize, (unsigned long long)s.sync_other, s.peak_cmd_bytes >> 10,
             s.peak_data_bytes >> 10);
    }
}

Counters ThreadedDevice::counters_snapshot() const {
    std::lock_guard<std::mutex> lock(state_mu_);
    return counters_snap_;
}

RenderThreadStats ThreadedDevice::render_thread_stats() const {
    RenderThreadStats s;
    s.frames = frames_submitted_;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        s.rt_busy_seconds = rt_busy_seconds_;
    }
    s.main_wait_seconds = main_wait_seconds_;
    s.sync_create = sync_create_;
    s.sync_readback = sync_readback_;
    s.sync_fence = sync_fence_;
    s.sync_resize = sync_resize_;
    s.sync_other = sync_other_;
    s.peak_cmd_bytes = peak_cmd_bytes_;
    s.peak_data_bytes = peak_data_bytes_;
    return s;
}

void ThreadedDevice::record_fence_locked(uint64_t vf, uint64_t inner_fence) {
    const bool already = inner_fence == 0 || inner_->fence_done(inner_fence);
    pending_fences_.push_back({vf, inner_fence, already});
    while (!pending_fences_.empty() && pending_fences_.front().done) {
        if (pending_fences_.front().vf > done_vf_.load(std::memory_order_relaxed)) {
            done_vf_.store(pending_fences_.front().vf, std::memory_order_release);
        }
        pending_fences_.pop_front();
    }
}

void ThreadedDevice::poll_pending_fences_locked() {
    for (FenceEntry& e : pending_fences_) {
        if (!e.done && (e.inner == 0 || inner_->fence_done(e.inner))) e.done = true;
    }
    while (!pending_fences_.empty() && pending_fences_.front().done) {
        if (pending_fences_.front().vf > done_vf_.load(std::memory_order_relaxed)) {
            done_vf_.store(pending_fences_.front().vf, std::memory_order_release);
        }
        pending_fences_.pop_front();
    }
}

void ThreadedDevice::worker_loop() {
    for (;;) {
        int idx = -1;
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            if (in_flight_locked_) {
                idx = work_idx_;
            } else if (stop_) {
                break;
            }
        }
        if (idx < 0) {
            rt_wake_.wait();
            continue;
        }
        execute_buffer(bufs_[idx]);
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            in_flight_locked_ = false;
            in_flight_.store(false, std::memory_order_release);
        }
        main_wake_.notify();
    }
}

void ThreadedDevice::execute_buffer(CommandBuffer& cb) {
    const double t0 = platform::now();
    size_t pos = 0;
    const auto& cmds = cb.cmds;
    const auto& data = cb.data;
    while (pos < cmds.size()) {
        Op op{};
        if (!read_pod(cmds, pos, op)) break;
        switch (op) {
            case Op::SetRenderTarget: {
                SetRenderTargetCmd c{};
                if (!read_pod(cmds, pos, c)) break;
                inner_->set_render_target(c.color, c.depth);
                break;
            }
            case Op::SetViewport: {
                Viewport v{};
                if (!read_pod(cmds, pos, v)) break;
                inner_->set_viewport(v);
                break;
            }
            case Op::SetScissor: {
                Viewport v{};
                if (!read_pod(cmds, pos, v)) break;
                inner_->set_scissor(v);
                break;
            }
            case Op::Clear: {
                ClearCmd c{};
                if (!read_pod(cmds, pos, c)) break;
                inner_->clear(c.color, c.rgba, c.depth, c.z, c.stencil, c.s);
                break;
            }
            case Op::SetConstants: {
                SetConstantsCmd c{};
                if (!read_pod(cmds, pos, c)) break;
                const void* ptr = c.size ? data.data() + c.data_off : nullptr;
                inner_->set_constants(c.stage, c.slot, ptr, c.size);
                break;
            }
            case Op::SetTexture: {
                SetTextureCmd c{};
                if (!read_pod(cmds, pos, c)) break;
                inner_->set_texture(c.stage, c.slot, c.tex);
                break;
            }
            case Op::SetSampler: {
                SetSamplerCmd c{};
                if (!read_pod(cmds, pos, c)) break;
                inner_->set_sampler(c.stage, c.slot, c.sampler);
                break;
            }
            case Op::Draw: {
                DrawHeaderCmd h{};
                if (!read_pod(cmds, pos, h)) break;
                VertexAttrib attribs[32];
                const int na = std::min<int>(h.attrib_count, 32);
                const size_t abytes = size_t(h.attrib_count) * sizeof(VertexAttrib);
                if (pos + abytes > cmds.size()) break;
                if (na > 0) std::memcpy(attribs, cmds.data() + pos, size_t(na) * sizeof(VertexAttrib));
                pos += abytes;

                DrawCall call;
                call.vs = h.vs;
                call.ps = h.ps;
                call.state = h.state;
                call.attribs = na > 0 ? attribs : nullptr;
                call.attrib_count = na;
                const int ns = std::min<int>(h.stream_count, 16);
                const size_t sbytes = size_t(h.stream_count) * sizeof(VertexStream);
                if (pos + sbytes > cmds.size()) break;
                if (ns > 0) std::memcpy(call.streams, cmds.data() + pos, size_t(ns) * sizeof(VertexStream));
                pos += sbytes;
                call.stream_count = ns;
                call.index_buffer = h.index_buffer;
                call.index32 = h.index32 != 0;
                call.topology = h.topology;
                call.index_count = h.index_count;
                call.first_index = h.first_index;
                call.base_vertex = h.base_vertex;
                inner_->draw(call);
                break;
            }
            case Op::UpdateBuffer: {
                UpdateBufferCmd c{};
                if (!read_pod(cmds, pos, c)) break;
                inner_->update_buffer(c.buf, data.data() + c.data_off, c.size);
                break;
            }
            case Op::WriteBuffer: {
                WriteBufferCmd c{};
                if (!read_pod(cmds, pos, c)) break;
                inner_->write_buffer(c.buf, c.offset, data.data() + c.data_off, c.size);
                break;
            }
            case Op::UpdateTexture: {
                UpdateTextureCmd c{};
                if (!read_pod(cmds, pos, c)) break;
                if (c.payload_idx < cb.large_payloads.size()) {
                    const auto& pl = cb.large_payloads[c.payload_idx];
                    inner_->update_texture(c.tex, c.mip, pl.data(), c.pitch);
                }
                break;
            }
            case Op::GenerateMips: {
                Texture* t = nullptr;
                if (!read_pod(cmds, pos, t)) break;
                inner_->generate_mips(t);
                break;
            }
            case Op::CopyTexture: {
                CopyTextureCmd c{};
                if (!read_pod(cmds, pos, c)) break;
                inner_->copy_texture(c.src, c.dst);
                break;
            }
            case Op::CopyBackbuffer: {
                Texture* dst = nullptr;
                if (!read_pod(cmds, pos, dst)) break;
                inner_->copy_backbuffer(dst);
                break;
            }
            case Op::InsertFence: {
                uint64_t vf = 0;
                if (!read_pod(cmds, pos, vf)) break;
                const uint64_t inf = inner_->insert_fence();
                std::lock_guard<std::mutex> lock(state_mu_);
                record_fence_locked(vf, inf);
                break;
            }
            case Op::ReleaseFence: {
                ReleaseFenceCmd c{};
                if (!read_pod(cmds, pos, c)) break;
                const uint64_t inf = inner_->release_fence(c.tex);
                std::lock_guard<std::mutex> lock(state_mu_);
                record_fence_locked(c.vf, inf);
                break;
            }
            case Op::DestroyTexture: {
                Texture* t = nullptr;
                if (!read_pod(cmds, pos, t)) break;
                delete t;
                break;
            }
            case Op::DestroyBuffer: {
                Buffer* b = nullptr;
                if (!read_pod(cmds, pos, b)) break;
                delete b;
                break;
            }
            case Op::DestroyProgram: {
                Program* p = nullptr;
                if (!read_pod(cmds, pos, p)) break;
                delete p;
                break;
            }
            case Op::Present: {
                int vsync = 0;
                if (!read_pod(cmds, pos, vsync)) break;
                inner_->present(vsync);
                break;
            }
            case Op::GpuFrameBegin: {
                int frame = 0;
                if (!read_pod(cmds, pos, frame)) break;
                inner_->gpu_frame_begin(frame);
                gpu_ring_skipped_.store(inner_->gpu_ring_skipped(), std::memory_order_release);
                break;
            }
            case Op::GpuStageBegin: {
                GpuStage s{};
                if (!read_pod(cmds, pos, s)) break;
                inner_->gpu_stage_begin(s);
                break;
            }
            case Op::GpuStageEnd: {
                GpuStage s{};
                if (!read_pod(cmds, pos, s)) break;
                inner_->gpu_stage_end(s);
                break;
            }
            case Op::GpuFrameEnd: {
                inner_->gpu_frame_end();
                break;
            }
        }
    }

    std::vector<GpuFrameTiming> timings;
    if (gpu_profiling_ && cb.has_present) inner_->gpu_collect_timings(timings, false);

    const double elapsed = platform::now() - t0;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        poll_pending_fences_locked();
        if (!timings.empty()) {
            pending_timings_.insert(pending_timings_.end(), timings.begin(), timings.end());
        }
        counters_snap_ = counters();
        rt_busy_seconds_ += elapsed;
    }
    cb.clear_after_exec();
}

// --- gfx::Device overrides -------------------------------------------------------------------

std::unique_ptr<Texture> ThreadedDevice::create_texture(const TextureDesc& desc, const void* data, size_t pitch) {
    flush_sync_reason(&sync_create_);
    SyncScope sync(in_sync_on_main_);
    std::unique_ptr<Texture> raw = inner_->create_texture(desc, data, pitch);
    if (!raw) return nullptr;
    auto proxy = std::make_unique<ProxyTexture>();
    proxy->owner = this;
    proxy->desc = raw->desc;
    proxy->mem_bytes = inner_->texture_memory(raw.get());
    proxy->inner = raw.release();
    return proxy;
}

void ThreadedDevice::update_texture(Texture* t, int mip, const void* data, size_t pitch) {
    auto* pt = static_cast<ProxyTexture*>(t);
    if (!pt || !pt->inner || !data || mip < 0) return;
    if (in_sync_on_main_ || !thread_running_) {
        inner_->update_texture(pt->inner, mip, data, pitch);
        return;
    }
    const int mw = std::max(1, pt->desc.width >> mip);
    const int mh = std::max(1, pt->desc.height >> mip);
    const int rows = is_block(pt->desc.format) ? (mh + 3) / 4 : mh;
    const size_t rp = pitch ? pitch : row_pitch(pt->desc.format, mw);
    const size_t bytes = rp * size_t(rows);
    const auto* src = static_cast<const uint8_t*>(data);
    const size_t idx = rec().large_payloads.size();
    rec().large_payloads.emplace_back(src, src + bytes);
    emit_pod(Op::UpdateTexture);
    emit_pod(UpdateTextureCmd{pt->inner, mip, pitch, idx});
}

void ThreadedDevice::generate_mips(Texture* t) {
    auto* pt = static_cast<ProxyTexture*>(t);
    if (!pt || !pt->inner) return;
    if (in_sync_on_main_ || !thread_running_) {
        inner_->generate_mips(pt->inner);
        return;
    }
    emit_pod(Op::GenerateMips);
    emit_pod(pt->inner);
}

std::unique_ptr<Buffer> ThreadedDevice::create_buffer(BufferKind kind, size_t size, const void* data, BufferUsage usage) {
    flush_sync_reason(&sync_create_);
    SyncScope sync(in_sync_on_main_);
    std::unique_ptr<Buffer> raw = inner_->create_buffer(kind, size, data, usage);
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        counters_snap_ = counters();
    }
    if (!raw) return nullptr;
    auto proxy = std::make_unique<ProxyBuffer>();
    proxy->owner = this;
    proxy->kind = raw->kind;
    proxy->usage = raw->usage;
    proxy->size = raw->size;
    proxy->inner = raw.release();
    return proxy;
}

bool ThreadedDevice::update_buffer(Buffer* b, const void* data, size_t size) {
    auto* pb = static_cast<ProxyBuffer*>(b);
    if (!pb || !pb->inner || !data || !size || size > pb->size) return false;
    if (in_sync_on_main_ || !thread_running_) {
        const bool ok = inner_->update_buffer(pb->inner, data, size);
        std::lock_guard<std::mutex> lock(state_mu_);
        counters_snap_ = counters();
        return ok;
    }
    if (take_injected_buffer_update_failure()) return false;
    const size_t off = alloc_data(data, size);
    emit_pod(Op::UpdateBuffer);
    emit_pod(UpdateBufferCmd{pb->inner, off, size});
    return true;
}

bool ThreadedDevice::write_buffer(Buffer* b, size_t offset, const void* data, size_t size) {
    auto* pb = static_cast<ProxyBuffer*>(b);
    if (!pb || !pb->inner || !data || !size || offset >= pb->size || size > pb->size - offset) return false;
    if (in_sync_on_main_ || !thread_running_) {
        const bool ok = inner_->write_buffer(pb->inner, offset, data, size);
        std::lock_guard<std::mutex> lock(state_mu_);
        counters_snap_ = counters();
        return ok;
    }
    const size_t off = alloc_data(data, size);
    emit_pod(Op::WriteBuffer);
    emit_pod(WriteBufferCmd{pb->inner, offset, off, size});
    return true;
}

uint64_t ThreadedDevice::insert_fence() {
    const uint64_t vf = next_vf_++;
    if (in_sync_on_main_ || !thread_running_) {
        const uint64_t inf = inner_->insert_fence();
        submitted_vf_.store(vf, std::memory_order_release);
        std::lock_guard<std::mutex> lock(state_mu_);
        record_fence_locked(vf, inf);
        return vf;
    }
    emit_pod(Op::InsertFence);
    emit_pod(vf);
    return vf;
}

bool ThreadedDevice::fence_done(uint64_t fence) {
    if (fence <= done_vf_.load(std::memory_order_acquire)) return true;
    if (fence >= kCurrentFrameFence) return false;

    if (in_sync_on_main_ || !thread_running_) {
        std::lock_guard<std::mutex> lock(state_mu_);
        poll_pending_fences_locked();
        if (fence <= done_vf_.load(std::memory_order_acquire)) return true;
        for (const FenceEntry& e : pending_fences_)
            if (e.vf == fence) return e.done;
        return false;
    }

    const uint64_t sub = submitted_vf_.load(std::memory_order_acquire);
    if (fence > sub) {
        // Unsubmitted fence sitting in the currently recording buffer. On a single check (e.g.
        // geometry::end_frame or probe_first_scene_fence), return false without stalling. If a
        // caller polls the same unsubmitted fence in a loop while the render thread is idle
        // (e.g. standalone probe without present), submit the buffer asynchronously so it runs.
        if (fence == last_polled_unsub_vf_) {
            if (++unsub_poll_count_ >= 2 && !in_flight_.load(std::memory_order_acquire) && !rec().empty()) {
                unsub_poll_count_ = 0;
                submit_rec(false);
            }
        } else {
            last_polled_unsub_vf_ = fence;
            unsub_poll_count_ = 1;
        }
        return false;
    }

    // Already submitted. If the render thread is idle (not touching inner_), poll inner_ now so
    // polling loops without further presents observe GPU completion immediately.
    if (!in_flight_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(state_mu_);
        if (!in_flight_locked_) {
            poll_pending_fences_locked();
            if (fence <= done_vf_.load(std::memory_order_acquire)) return true;
            for (const FenceEntry& e : pending_fences_)
                if (e.vf == fence) return e.done;
        }
    }
    return fence <= done_vf_.load(std::memory_order_acquire);
}

bool ThreadedDevice::fence_waitable(uint64_t fence) {
    if (fence <= done_vf_.load(std::memory_order_acquire)) return true;
    if (fence >= kCurrentFrameFence) return false;
    if (fence > submitted_vf_.load(std::memory_order_acquire)) return false;
    if (fence <= presented_vf_.load(std::memory_order_acquire)) return true;
    if (!in_sync_on_main_ && thread_running_) wait_for_render_thread();
    std::lock_guard<std::mutex> lock(state_mu_);
    poll_pending_fences_locked();
    if (fence <= done_vf_.load(std::memory_order_acquire)) return true;
    for (const FenceEntry& e : pending_fences_) {
        if (e.vf == fence) return e.done || inner_->fence_waitable(e.inner);
    }
    return false;
}

bool ThreadedDevice::wait_fence(uint64_t fence) {
    if (fence_done(fence)) return true;
    if (fence >= kCurrentFrameFence) return false;
    if (fence > submitted_vf_.load(std::memory_order_acquire)) return false;

    if (!in_sync_on_main_ && thread_running_) {
        sync_fence_++;
        wait_for_render_thread();
    }
    SyncScope sync(in_sync_on_main_);
    uint64_t inner_f = 0;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        poll_pending_fences_locked();
        if (fence <= done_vf_.load(std::memory_order_acquire)) return true;
        for (const FenceEntry& e : pending_fences_) {
            if (e.vf == fence) {
                if (e.done) return true;
                inner_f = e.inner;
                break;
            }
        }
    }
    if (!inner_f) return fence_done(fence);
    const bool ok = inner_->wait_fence(inner_f);
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        poll_pending_fences_locked();
    }
    return ok;
}

uint64_t ThreadedDevice::release_fence(Texture* t) {
    auto* pt = static_cast<ProxyTexture*>(t);
    if (pt) {
        for (int s = 0; s < 2; s++)
            for (int i = 0; i < 16; i++)
                if (bound_tex_[s][i] == pt) bound_tex_[s][i] = nullptr;
    }
    const uint64_t vf = next_vf_++;
    if (in_sync_on_main_ || !thread_running_) {
        const uint64_t inf = inner_->release_fence(pt ? pt->inner : nullptr);
        submitted_vf_.store(vf, std::memory_order_release);
        std::lock_guard<std::mutex> lock(state_mu_);
        record_fence_locked(vf, inf);
        return vf;
    }
    emit_pod(Op::ReleaseFence);
    emit_pod(ReleaseFenceCmd{pt ? pt->inner : nullptr, vf});
    return vf;
}

uint64_t ThreadedDevice::texture_fence(const Texture* t) {
    auto* pt = static_cast<const ProxyTexture*>(t);
    if (!pt || !pt->inner) return 0;
    if (in_sync_on_main_ || !thread_running_) {
        const uint64_t inf = inner_->texture_fence(pt->inner);
        if (!inf) return 0;
        if (inner_->fence_done(inf)) return 1;
        const uint64_t vf = next_vf_++;
        submitted_vf_.store(vf, std::memory_order_release);
        std::lock_guard<std::mutex> lock(state_mu_);
        record_fence_locked(vf, inf);
        return vf;
    }
    if (pt->last_use_frame == 0) return 0;
    if (pt->last_use_frame == rec_frame_id_) return kCurrentFrameFence;
    auto it = frame_end_vf_.find(pt->last_use_frame);
    if (it == frame_end_vf_.end()) return 1;  // pruned: already completed
    return it->second;
}

size_t ThreadedDevice::texture_memory_for(const TextureDesc& d) { return inner_->texture_memory_for(d); }

size_t ThreadedDevice::texture_memory(const Texture* t) {
    auto* pt = static_cast<const ProxyTexture*>(t);
    return pt ? pt->mem_bytes : 0;
}

bool ThreadedDevice::texture_bound(const Texture* t) {
    if (!t) return false;
    for (int s = 0; s < 2; s++)
        for (int i = 0; i < 16; i++)
            if (bound_tex_[s][i] == t) return true;
    return false;
}

std::unique_ptr<Program> ThreadedDevice::create_program(Stage stage, const void* blob, size_t size,
                                                        const ProgramLayout* layout) {
    flush_sync_reason(&sync_create_);
    SyncScope sync(in_sync_on_main_);
    std::unique_ptr<Program> raw = inner_->create_program(stage, blob, size, layout);
    if (!raw) return nullptr;
    auto proxy = std::make_unique<ProxyProgram>();
    proxy->owner = this;
    proxy->stage = raw->stage;
    proxy->inputs = raw->inputs;
    proxy->system_values = raw->system_values;
    proxy->inner = raw.release();
    return proxy;
}

void ThreadedDevice::set_render_target(Texture* color, Texture* depth) {
    auto* c = static_cast<ProxyTexture*>(color);
    auto* d = static_cast<ProxyTexture*>(depth);
    cur_color_ = c;
    cur_depth_ = d;
    refresh_target_size();
    if (c || d) {
        for (int s = 0; s < 2; s++)
            for (int i = 0; i < 16; i++)
                if (bound_tex_[s][i] && (bound_tex_[s][i] == c || bound_tex_[s][i] == d)) bound_tex_[s][i] = nullptr;
    }
    if (in_sync_on_main_ || !thread_running_) {
        inner_->set_render_target(c ? c->inner : nullptr, d ? d->inner : nullptr);
        return;
    }
    emit_pod(Op::SetRenderTarget);
    emit_pod(SetRenderTargetCmd{c ? c->inner : nullptr, d ? d->inner : nullptr});
}

void ThreadedDevice::target_size(int& width, int& height) const {
    width = target_w_;
    height = target_h_;
}

void ThreadedDevice::set_viewport(const Viewport& v) {
    if (in_sync_on_main_ || !thread_running_) {
        inner_->set_viewport(v);
        return;
    }
    emit_pod(Op::SetViewport);
    emit_pod(v);
}

void ThreadedDevice::set_scissor(const Viewport& v) {
    if (in_sync_on_main_ || !thread_running_) {
        inner_->set_scissor(v);
        return;
    }
    emit_pod(Op::SetScissor);
    emit_pod(v);
}

void ThreadedDevice::clear(bool color, const float rgba[4], bool depth, float z, bool stencil, uint8_t s) {
    if (cur_color_) cur_color_->last_use_frame = rec_frame_id_;
    if (cur_depth_) cur_depth_->last_use_frame = rec_frame_id_;
    if (in_sync_on_main_ || !thread_running_) {
        inner_->clear(color, rgba, depth, z, stencil, s);
        return;
    }
    ClearCmd c{};
    c.color = color;
    c.depth = depth;
    c.stencil = stencil;
    c.s = s;
    if (rgba) std::memcpy(c.rgba, rgba, sizeof c.rgba);
    c.z = z;
    emit_pod(Op::Clear);
    emit_pod(c);
}

void ThreadedDevice::set_constants(Stage stage, int slot, const void* data, size_t size) {
    const int st = int(stage);
    if (st < 0 || st >= 2 || slot < 0 || slot >= 16) return;
    if (size && !data) return;
    auto& sh = shadow_cb_[st][slot];
    if (shadow_cb_valid_[st][slot] && sh.size() == size && (size == 0 || std::memcmp(sh.data(), data, size) == 0)) {
        return;
    }
    sh.resize(size);
    if (size) std::memcpy(sh.data(), data, size);
    shadow_cb_valid_[st][slot] = true;
    if (in_sync_on_main_ || !thread_running_) {
        inner_->set_constants(stage, slot, data, size);
        return;
    }
    const size_t off = size ? alloc_data(data, size) : 0;
    emit_pod(Op::SetConstants);
    emit_pod(SetConstantsCmd{stage, slot, off, size});
}

void ThreadedDevice::set_texture(Stage stage, int slot, Texture* t) {
    const int st = int(stage);
    if (st < 0 || st >= 2 || slot < 0 || slot >= 16) return;
    auto* pt = static_cast<ProxyTexture*>(t);
    const bool is_target = pt && (pt == cur_color_ || pt == cur_depth_);
    bound_tex_[st][slot] = is_target ? nullptr : pt;
    if (in_sync_on_main_ || !thread_running_) {
        inner_->set_texture(stage, slot, pt ? pt->inner : nullptr);
        return;
    }
    emit_pod(Op::SetTexture);
    emit_pod(SetTextureCmd{stage, slot, pt ? pt->inner : nullptr});
}

void ThreadedDevice::set_sampler(Stage stage, int slot, const Sampler& s) {
    const int st = int(stage);
    if (st < 0 || st >= 2 || slot < 0 || slot >= 16) return;
    if (in_sync_on_main_ || !thread_running_) {
        inner_->set_sampler(stage, slot, s);
        return;
    }
    emit_pod(Op::SetSampler);
    emit_pod(SetSamplerCmd{stage, slot, s});
}

void ThreadedDevice::draw(const DrawCall& call) {
    mark_bound_used();
    auto* vs = static_cast<ProxyProgram*>(call.vs);
    auto* ps = static_cast<ProxyProgram*>(call.ps);
    auto* ib = static_cast<ProxyBuffer*>(call.index_buffer);
    if (in_sync_on_main_ || !thread_running_) {
        DrawCall unwrapped = call;
        unwrapped.vs = vs ? vs->inner : nullptr;
        unwrapped.ps = ps ? ps->inner : nullptr;
        unwrapped.index_buffer = ib ? ib->inner : nullptr;
        for (int i = 0; i < call.stream_count && i < 16; i++) {
            auto* vb = static_cast<ProxyBuffer*>(call.streams[i].buffer);
            unwrapped.streams[i].buffer = vb ? vb->inner : nullptr;
        }
        inner_->draw(unwrapped);
        return;
    }
    const int na = call.attribs && call.attrib_count > 0 ? std::min(call.attrib_count, 32) : 0;
    const int ns = call.stream_count > 0 ? std::min(call.stream_count, 16) : 0;
    DrawHeaderCmd h{};
    h.vs = vs ? vs->inner : nullptr;
    h.ps = ps ? ps->inner : nullptr;
    h.state = call.state;
    h.index_buffer = ib ? ib->inner : nullptr;
    h.index_count = call.index_count;
    h.first_index = call.first_index;
    h.base_vertex = call.base_vertex;
    h.topology = call.topology;
    h.index32 = call.index32 ? 1 : 0;
    h.attrib_count = uint8_t(na);
    h.stream_count = uint8_t(ns);
    emit_pod(Op::Draw);
    emit_pod(h);
    if (na > 0) emit_bytes(call.attribs, size_t(na) * sizeof(VertexAttrib));
    for (int i = 0; i < ns; i++) {
        VertexStream vs_unwrapped = call.streams[i];
        auto* vb = static_cast<ProxyBuffer*>(call.streams[i].buffer);
        vs_unwrapped.buffer = vb ? vb->inner : nullptr;
        emit_pod(vs_unwrapped);
    }
}

void ThreadedDevice::backbuffer_size(int& width, int& height) const {
    width = bb_w_;
    height = bb_h_;
}

void ThreadedDevice::resize(int width, int height) {
    flush_sync_reason(&sync_resize_);
    SyncScope sync(in_sync_on_main_);
    inner_->resize(width, height);
    inner_->backbuffer_size(bb_w_, bb_h_);
    refresh_target_size();
}

void ThreadedDevice::present(int vsync) {
    if (in_sync_on_main_ || !thread_running_) {
        inner_->present(vsync);
        return;
    }
    emit_pod(Op::Present);
    emit_pod(vsync);
    submit_rec(true);
}

bool ThreadedDevice::pump_events() {
    // Win32 message pumping must always run on the main thread that owns the HWND.
    return inner_->pump_events();
}

bool ThreadedDevice::read_pixels(Texture* t, int x, int y, int width, int height, std::vector<uint8_t>& rgba) {
    flush_sync_reason(&sync_readback_);
    SyncScope sync(in_sync_on_main_);
    auto* pt = static_cast<ProxyTexture*>(t);
    return inner_->read_pixels(pt ? pt->inner : nullptr, x, y, width, height, rgba);
}

void ThreadedDevice::copy_texture(Texture* src, Texture* dst) {
    auto* ps = static_cast<ProxyTexture*>(src);
    auto* pd = static_cast<ProxyTexture*>(dst);
    if (!ps || !pd || !ps->inner || !pd->inner) return;
    ps->last_use_frame = rec_frame_id_;
    pd->last_use_frame = rec_frame_id_;
    if (in_sync_on_main_ || !thread_running_) {
        inner_->copy_texture(ps->inner, pd->inner);
        return;
    }
    emit_pod(Op::CopyTexture);
    emit_pod(CopyTextureCmd{ps->inner, pd->inner});
}

bool ThreadedDevice::copy_backbuffer(Texture* dst) {
    auto* pd = static_cast<ProxyTexture*>(dst);
    if (!pd || !pd->inner || !inner_->grabs()) return false;
    if (in_sync_on_main_ || !thread_running_) return inner_->copy_backbuffer(pd->inner);
    if (pd->desc.width != bb_w_ || pd->desc.height != bb_h_ || pd->desc.format != Format::RGBA8) return false;
    pd->last_use_frame = rec_frame_id_;
    emit_pod(Op::CopyBackbuffer);
    emit_pod(pd->inner);
    return true;
}

void ThreadedDevice::gpu_frame_begin(int frame) {
    if (!gpu_profiling_) return;
    if (in_sync_on_main_ || !thread_running_) {
        inner_->gpu_frame_begin(frame);
        gpu_ring_skipped_.store(inner_->gpu_ring_skipped(), std::memory_order_release);
        return;
    }
    emit_pod(Op::GpuFrameBegin);
    emit_pod(frame);
}

void ThreadedDevice::gpu_stage_begin(GpuStage stage) {
    if (!gpu_profiling_) return;
    if (in_sync_on_main_ || !thread_running_) {
        inner_->gpu_stage_begin(stage);
        return;
    }
    emit_pod(Op::GpuStageBegin);
    emit_pod(stage);
}

void ThreadedDevice::gpu_stage_end(GpuStage stage) {
    if (!gpu_profiling_) return;
    if (in_sync_on_main_ || !thread_running_) {
        inner_->gpu_stage_end(stage);
        return;
    }
    emit_pod(Op::GpuStageEnd);
    emit_pod(stage);
}

void ThreadedDevice::gpu_frame_end() {
    if (!gpu_profiling_) return;
    if (in_sync_on_main_ || !thread_running_) {
        inner_->gpu_frame_end();
        return;
    }
    emit_pod(Op::GpuFrameEnd);
}

void ThreadedDevice::gpu_collect_timings(std::vector<GpuFrameTiming>& out, bool flush) {
    if (!gpu_profiling_) return;
    if (flush) {
        flush_sync_reason(nullptr);
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            if (!pending_timings_.empty()) {
                out.insert(out.end(), pending_timings_.begin(), pending_timings_.end());
                pending_timings_.clear();
            }
        }
        SyncScope sync(in_sync_on_main_);
        inner_->gpu_collect_timings(out, true);
        return;
    }
    std::lock_guard<std::mutex> lock(state_mu_);
    if (!pending_timings_.empty()) {
        out.insert(out.end(), pending_timings_.begin(), pending_timings_.end());
        pending_timings_.clear();
    }
}

namespace {
ThreadedDevice* g_threaded = nullptr;
bool g_wrap_decided = false;
bool g_rt_enabled = false;
}  // namespace

bool render_thread_enabled() {
    if (g_wrap_decided) return g_rt_enabled;
    const char* env = std::getenv("RADICAL_RENDER_THREAD");
    return !(env && std::strcmp(env, "0") == 0);
}

Device* wrap_device_for_render_thread(Device* backend) {
    if (!backend) return nullptr;
    if (!g_wrap_decided) {
        g_wrap_decided = true;
        const char* env = std::getenv("RADICAL_RENDER_THREAD");
        g_rt_enabled = !(env && std::strcmp(env, "0") == 0);
        if (g_rt_enabled) {
            g_threaded = new ThreadedDevice(backend);
            if (g_threaded->running()) {
                std::atexit(shutdown_render_thread);
                RLOG("gfx", "render thread enabled (RADICAL_RENDER_THREAD=1)");
            } else {
                delete g_threaded;
                g_threaded = nullptr;
                g_rt_enabled = false;
            }
        } else {
            RLOG("gfx", "render thread disabled (RADICAL_RENDER_THREAD=0)");
        }
    }
    return g_threaded ? static_cast<Device*>(g_threaded) : backend;
}

Device* existing_wrapped_device(Device* backend) {
    if (!backend) return nullptr;
    return g_threaded ? static_cast<Device*>(g_threaded) : backend;
}

void flush_render_thread() {
    if (g_threaded) g_threaded->flush_sync();
}

void shutdown_render_thread() {
    if (g_threaded) g_threaded->shutdown();
}

Counters counters_snapshot() {
    if (g_threaded) return g_threaded->counters_snapshot();
    return counters();
}

}  // namespace radical::gfx
