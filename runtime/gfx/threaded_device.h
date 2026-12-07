// Threaded graphics command-buffer proxy wrapping any gfx::Device backend (D3D11 or sceGxm).
//
// The main thread records frame N's GPU commands into a double-buffered command stream while a
// dedicated NativeThread (never paused by Boehm GC) executes frame N-1 on the underlying device.
// Controlled by RADICAL_RENDER_THREAD=0/1 (enabled by default; 0 bypasses the proxy completely).
//
// Threading & lifetime invariants:
// - While in_flight_ is true, the render thread has exclusive access to inner_ (except immutable
//   queries and Win32 pump_events()).
// - Resource destruction (~Texture, ~Buffer, ~Program) defers deletion of the inner resource via
//   a command in the current frame's stream so in-flight frame N-1 and earlier frame N draws keep
//   valid inner pointers. During a main-thread synchronous call (e.g. create_texture ->
//   reclaim_memory), inner resources are destroyed immediately so CDRAM is freed for the retry.
// - Synchronous operations (create_*, read_pixels, resize, wait_fence, flush) drain the render
//   thread idle and execute on the main thread with exclusive access to inner_, preserving exact
//   failure semantics, reclaim_memory() re-entrancy, Win32 HWND affinity, and profile::Excluded.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "core/native_thread.h"
#include "gfx/device.h"

namespace radical::gfx {

// Wraps a backend device in ThreadedDevice when RADICAL_RENDER_THREAD != "0"; returns backend
// directly when disabled (zero wrapper overhead).
Device* wrap_device_for_render_thread(Device* backend);
Device* existing_wrapped_device(Device* backend);

struct RenderThreadStats {
    uint64_t frames = 0;
    double rt_busy_seconds = 0;
    double main_wait_seconds = 0;
    uint64_t sync_create = 0;
    uint64_t sync_readback = 0;
    uint64_t sync_fence = 0;
    uint64_t sync_resize = 0;
    uint64_t sync_other = 0;
    size_t peak_cmd_bytes = 0;
    size_t peak_data_bytes = 0;
};

class ThreadedDevice final : public Device {
public:
    explicit ThreadedDevice(Device* inner);
    ~ThreadedDevice() override;

    ThreadedDevice(const ThreadedDevice&) = delete;
    ThreadedDevice& operator=(const ThreadedDevice&) = delete;

    // Drains all recorded and in-flight commands to completion on the render thread.
    void flush_sync();
    // Drains pending work, logs summary stats once, and joins the render thread cleanly.
    void shutdown();

    bool running() const { return thread_running_; }
    Counters counters_snapshot() const;
    RenderThreadStats render_thread_stats() const;

    // --- gfx::Device ---
    std::unique_ptr<Texture> create_texture(const TextureDesc& desc, const void* data, size_t pitch) override;
    void update_texture(Texture* t, int mip, const void* data, size_t pitch) override;
    void generate_mips(Texture* t) override;
    std::unique_ptr<Buffer> create_buffer(BufferKind kind, size_t size, const void* data, BufferUsage usage) override;
    bool update_buffer(Buffer* b, const void* data, size_t size) override;
    bool write_buffer(Buffer* b, size_t offset, const void* data, size_t size) override;
    uint64_t insert_fence() override;
    bool fence_done(uint64_t fence) override;
    bool wait_fence(uint64_t fence) override;
    uint64_t release_fence(Texture* t) override;
    uint64_t texture_fence(const Texture* t) override;
    bool fence_waitable(uint64_t fence) override;
    size_t texture_memory_for(const TextureDesc& d) override;
    size_t texture_memory(const Texture* t) override;
    int max_texture_side() const override { return max_texture_side_; }
    bool texture_supported(const TextureDesc& d) const override { return inner_->texture_supported(d); }
    bool texture_bound(const Texture* t) override;
    std::unique_ptr<Program> create_program(Stage stage, const void* blob, size_t size, const ProgramLayout* layout) override;

    void set_render_target(Texture* color, Texture* depth) override;
    void target_size(int& width, int& height) const override;
    void set_viewport(const Viewport& v) override;
    void set_scissor(const Viewport& v) override;
    void clear(bool color, const float rgba[4], bool depth, float z, bool stencil, uint8_t s) override;
    void set_constants(Stage stage, int slot, const void* data, size_t size) override;
    void set_texture(Stage stage, int slot, Texture* t) override;
    void set_sampler(Stage stage, int slot, const Sampler& s) override;
    void draw(const DrawCall& call) override;

    void backbuffer_size(int& width, int& height) const override;
    void resize(int width, int height) override;
    void present(int vsync) override;
    bool pump_events() override;
    bool read_pixels(Texture* t, int x, int y, int width, int height, std::vector<uint8_t>& rgba) override;
    void copy_texture(Texture* src, Texture* dst) override;
    bool copy_backbuffer(Texture* dst) override;
    bool grabs() const override { return inner_->grabs(); }
    bool hdr_targets() const override { return hdr_targets_; }

    bool gpu_profiling() const override { return gpu_profiling_; }
    bool gpu_timings_are_cpu_submit() const override { return gpu_timings_are_cpu_submit_; }
    void gpu_frame_begin(int frame) override;
    void gpu_stage_begin(GpuStage stage) override;
    void gpu_stage_end(GpuStage stage) override;
    void gpu_frame_end() override;
    void gpu_collect_timings(std::vector<GpuFrameTiming>& out, bool flush) override;
    uint64_t gpu_ring_skipped() const override { return gpu_ring_skipped_.load(std::memory_order_acquire); }

private:
    class ProxyTexture;
    class ProxyBuffer;
    class ProxyProgram;

    struct CommandBuffer {
        std::vector<uint8_t> cmds;
        std::vector<uint8_t> data;
        std::vector<std::vector<uint8_t>> large_payloads;
        uint64_t frame_id = 0;
        bool has_present = false;
        void clear_after_exec();
        bool empty() const { return cmds.empty(); }
    };

    struct FenceEntry {
        uint64_t vf = 0;
        uint64_t inner = 0;
        bool done = false;
    };

    CommandBuffer& rec() { return bufs_[rec_idx_]; }
    void emit_bytes(const void* src, size_t n);
    template <class T>
    void emit_pod(const T& v) {
        emit_bytes(&v, sizeof(T));
    }
    size_t alloc_data(const void* src, size_t n);

    void on_destroy_texture(ProxyTexture* t);
    void on_destroy_buffer(ProxyBuffer* b);
    void on_destroy_program(ProxyProgram* p);

    void mark_bound_used();
    void wait_for_render_thread();
    void submit_rec(bool is_present);
    void flush_sync_reason(uint64_t* counter);
    void worker_loop();
    void execute_buffer(CommandBuffer& cb);
    void poll_pending_fences_locked();
    void record_fence_locked(uint64_t vf, uint64_t inner_fence);
    void refresh_target_size();
    void invalidate_cb_shadow();

    Device* inner_ = nullptr;
    int bb_w_ = 0, bb_h_ = 0;
    int max_texture_side_ = 16384;
    bool hdr_targets_ = false;
    bool gpu_profiling_ = false;
    bool gpu_timings_are_cpu_submit_ = false;

    // Main-thread shadow state for instant queries and constant-buffer deduplication.
    ProxyTexture* cur_color_ = nullptr;
    ProxyTexture* cur_depth_ = nullptr;
    int target_w_ = 0, target_h_ = 0;
    ProxyTexture* bound_tex_[2][16] = {};
    std::vector<uint8_t> shadow_cb_[2][16];
    bool shadow_cb_valid_[2][16] = {};

    // Double-buffered command streams.
    CommandBuffer bufs_[2];
    int rec_idx_ = 0;
    uint64_t rec_frame_id_ = 1;

    // Virtual fence tracking.
    static constexpr uint64_t kCurrentFrameFence = ~uint64_t(1);
    uint64_t next_vf_ = 2;  // 1 is the completed sentinel (matching GXM)
    std::atomic<uint64_t> done_vf_{1};
    std::atomic<uint64_t> submitted_vf_{1};
    std::atomic<uint64_t> presented_vf_{1};
    uint64_t last_polled_unsub_vf_ = 0;
    int unsub_poll_count_ = 0;
    std::unordered_map<uint64_t, uint64_t> frame_end_vf_;  // frame_id -> end_vf (main thread only)

    // Worker thread and synchronization.
    platform::NativeThread thread_;
    platform::WakeSignal rt_wake_;
    platform::WakeSignal main_wake_;
    mutable std::mutex state_mu_;
    bool in_flight_locked_ = false;
    std::atomic<bool> in_flight_{false};
    int work_idx_ = 0;
    bool stop_ = false;
    bool thread_running_ = false;
    bool in_sync_on_main_ = false;
    bool stats_logged_ = false;

    // Protected by state_mu_.
    std::deque<FenceEntry> pending_fences_;
    Counters counters_snap_{};
    std::vector<GpuFrameTiming> pending_timings_;
    std::atomic<uint64_t> gpu_ring_skipped_{0};

    // Telemetry (main thread updates sync/wait/peaks; render thread updates rt_busy_seconds_ under state_mu_).
    uint64_t frames_submitted_ = 0;
    double rt_busy_seconds_ = 0;
    double main_wait_seconds_ = 0;
    uint64_t sync_create_ = 0;
    uint64_t sync_readback_ = 0;
    uint64_t sync_fence_ = 0;
    uint64_t sync_resize_ = 0;
    uint64_t sync_other_ = 0;
    size_t peak_cmd_bytes_ = 0;
    size_t peak_data_bytes_ = 0;
};

}  // namespace radical::gfx
