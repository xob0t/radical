// Frame and memory statistics for the log; see stats.h.
#include "player/stats.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include "audio/audio.h"
#include "core/log.h"
#include "core/native_thread.h"
#include "core/object.h"
#include "core/platform.h"
#include "core/profile.h"
#include "gfx/device.h"
#include "player/frame_record.h"
#include "render/geometry_pool.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/texture_pack.h"
#include "render/texture_subst.h"
#include "scripting/il2cpp_api.h"

namespace radical::player::stats {

namespace {

constexpr int kWindow = 300;     // frames per log line, as timing's
constexpr int kSkipFrames = 10;  // start-up frames left out of the whole-run figures

std::vector<float> g_window;  // work ms of the current window
std::vector<float> g_all;     // work ms of every frame after kSkipFrames
int g_window_first = -1;
int64_t g_last_gc_used = -1;
int g_slow_logged = 0;
int g_thread_lines = 0;
constexpr float kSlowMs = 50.0f;  // frames slower than this get their own line
constexpr int kSlowLines = 200;   // at most this many
// Frames slower than this also say which threads had the CPU (platform::thread_report; the PS Vita only), at most
// kThreadLines times: a stalled main thread is often one that a busy thread of higher priority keeps off its core.
constexpr float kThreadMs = 80.0f;
constexpr int kThreadLines = 60;
constexpr int kStartupFrames[] = {0, 100};  // frames whose end gets a "start-up" line

// The per-frame record (frames.tsv, player/frame_record.h): kColumns values a frame, then the host's.
const char* const kColumns[] = {"frame", "work_ms", "trim_ms", "draw_mesh", "device_draws", "tp_resident_mib",
                                "tp_in_flight_mib", "tp_drawn", "tp_loads", "tp_evictions", "tp_waits", "tp_load_ms",
                                "tp_wait_ms", "tp_redirected", "tp_from_source", "tp_main_loads", "tp_preload_hits",
                                "tp_preload_waits", "tp_main_load_ms", "tp_preload_wait_ms", "tp_preload_queued",
                                "tp_preloaded", "tp_preload_wasted", "tp_preload_cancelled", "tp_worker_ms",
                                "tp_prepared_mib", "tp_main_read_ms", "tp_main_hash_ms", "tp_main_decode_ms",
                                "tp_worker_read_ms", "tp_worker_hash_ms", "tp_worker_decode_ms", "tp_main_open_ms",
                                "tp_worker_open_ms", "tp_worker_gated_ms", "tp_hints", "tp_preload_promoted", "au_plays", "au_clip_reads", "au_opens",
                                "au_main_ms", "au_start_ms", "au_read_ms", "au_open_ms", "au_file_ms",
                                "au_worker_reads", "au_worker_opens", "au_worker_ms", "au_starts", "au_start_delay_ms",
                                "au_waiting", "au_primes", "au_out_gaps", "au_out_gap_ms", "au_mix_max_ms",
                                "host_ms"};
constexpr size_t kBaseColumns = sizeof kColumns / sizeof kColumns[0];
std::string g_frames_path;
std::vector<std::string> g_host_names;
std::function<void(std::vector<float>&)> g_host_values;
std::function<void(int)> g_host_frame_begin;
FrameRecord g_record;
bool g_record_tried = false;
std::vector<float> g_row;
double g_trim_seconds = 0;  // the last trim(), part of the frame's work
// Frames that loaded pages: their loads and load time, for the run's "texture-pack per frame" line.
std::vector<float> g_load_counts, g_load_ms;
size_t g_recorded_frames = 0;

// Opt-in GPU timestamp record (RADICAL_GPU_PROFILE=1 -> gpu-profile.tsv beside frames.tsv).
std::FILE* g_gpu_file = nullptr;
bool g_gpu_file_tried = false;
std::string g_gpu_path;
std::vector<float> g_gpu_stages[int(gfx::Device::GpuStage::Count)];
uint64_t g_gpu_frames = 0;
uint64_t g_gpu_draws = 0, g_gpu_rt_switches = 0, g_gpu_state_changes = 0;
uint64_t g_gpu_tex_binds = 0, g_gpu_cb_uploads = 0, g_gpu_copies = 0;

// Per-frame draw figures of the current window.
struct DrawFrame {
    uint64_t draw_mesh, draw_mesh_now, device_draws, buffer_writes, buffer_write_bytes, batches, batched_draws;
};
std::vector<DrawFrame> g_draw_window;
DrawFrame g_draw_last{};

DrawFrame draw_totals() {
    const auto& r = render::render_counters();
    const auto& g = gfx::counters();
    return {r.draw_mesh, r.draw_mesh_now, g.draws, g.buffer_writes, g.buffer_write_bytes, r.batches, r.batched_draws};
}

double mib(double bytes) { return bytes / (1024.0 * 1024.0); }

// The q-quantile (0..1) of `v`, nearest rank; `v` is reordered.
float quantile(std::vector<float>& v, double q) {
    if (v.empty()) return 0;
    size_t k = size_t(q * double(v.size() - 1) + 0.5);
    std::nth_element(v.begin(), v.begin() + ptrdiff_t(k), v.end());
    return v[k];
}

void collect_gpu_timings(bool flush) {
    gfx::Device* dev = gfx::existing_device();
    if (!dev || !dev->gpu_profiling()) return;
    std::vector<gfx::Device::GpuFrameTiming> batch;
    dev->gpu_collect_timings(batch, flush);
    if (batch.empty()) return;
    if (!g_gpu_file_tried && !g_frames_path.empty()) {
        g_gpu_file_tried = true;
        const size_t slash = g_frames_path.find_last_of("/\\");
        g_gpu_path = (slash == std::string::npos ? std::string() : g_frames_path.substr(0, slash + 1)) + "gpu-profile.tsv";
        g_gpu_file = std::fopen(g_gpu_path.c_str(), "wb");
        if (g_gpu_file) {
            std::fputs("frame\tgpu_frame_ms\tscene_draw_ms\tpost_process_ms\thdr_copy_ms\tui_canvas_ms\t"
                       "final_resolve_ms\tdraws\trt_switches\tstate_changes\ttexture_binds\tcb_uploads\tcopies\n",
                       g_gpu_file);
        } else {
            RWARN("gpu-profile", "couldn't open %s", g_gpu_path.c_str());
        }
    }
    using S = gfx::Device::GpuStage;
    for (const auto& t : batch) {
        if (g_gpu_file) {
            std::fprintf(g_gpu_file, "%d\t%.4f\t%.4f\t%.4f\t%.4f\t%.4f\t%.4f\t%u\t%u\t%u\t%u\t%u\t%u\n",
                         t.frame, t.stage_ms[int(S::Frame)], t.stage_ms[int(S::SceneDraw)],
                         t.stage_ms[int(S::PostProcess)], t.stage_ms[int(S::HdrCopy)],
                         t.stage_ms[int(S::UiCanvas)], t.stage_ms[int(S::FinalResolve)],
                         t.draws, t.rt_switches, t.state_changes, t.texture_binds, t.cb_uploads, t.copies);
        }
        if (t.frame >= kSkipFrames) {
            for (int s = 0; s < int(S::Count); s++) g_gpu_stages[s].push_back(t.stage_ms[s]);
            g_gpu_frames++;
            g_gpu_draws += t.draws;
            g_gpu_rt_switches += t.rt_switches;
            g_gpu_state_changes += t.state_changes;
            g_gpu_tex_binds += t.texture_binds;
            g_gpu_cb_uploads += t.cb_uploads;
            g_gpu_copies += t.copies;
        }
    }
}

void finish_gpu_profile() {
    collect_gpu_timings(true);
    if (g_gpu_file) {
        std::fclose(g_gpu_file);
        g_gpu_file = nullptr;
        RLOG("gpu-profile", "per-frame GPU timings: %s", g_gpu_path.c_str());
    }
    if (g_gpu_frames == 0) return;
    using S = gfx::Device::GpuStage;
    auto p50 = [](int s) {
        std::vector<float> v = g_gpu_stages[s];
        return quantile(v, 0.5);
    };
    auto p99 = [](int s) {
        std::vector<float> v = g_gpu_stages[s];
        return quantile(v, 0.99);
    };
    const double inv = 1.0 / double(g_gpu_frames);
    RLOG("gpu-profile",
         "run (frames %d on, %llu frames): gpu_frame p50 %.3f p99 %.3f ms "
         "(scene %.3f, postfx %.3f, hdr_copy %.3f, ui %.3f, resolve %.3f ms p50); "
         "per frame avg: draws %.1f, rt_switches %.1f, state_changes %.1f, tex_binds %.1f, cb_uploads %.1f, copies %.1f",
         kSkipFrames, (unsigned long long)g_gpu_frames, p50(int(S::Frame)), p99(int(S::Frame)),
         p50(int(S::SceneDraw)), p50(int(S::PostProcess)), p50(int(S::HdrCopy)),
         p50(int(S::UiCanvas)), p50(int(S::FinalResolve)),
         double(g_gpu_draws) * inv, double(g_gpu_rt_switches) * inv, double(g_gpu_state_changes) * inv,
         double(g_gpu_tex_binds) * inv, double(g_gpu_cb_uploads) * inv, double(g_gpu_copies) * inv);
}

size_t texture_device_bytes(const gfx::Texture* t) {
    if (!t) return 0;
    size_t total = 0;
    int w = t->desc.width, h = t->desc.height;
    for (int m = 0; m < std::max(1, t->desc.mips); m++) {
        total += gfx::image_size(t->desc.format, std::max(1, w), std::max(1, h));
        w >>= 1;
        h >>= 1;
    }
    return total;
}

void log_memory(const char* when) {
    // A figure that can't be read is logged as "unavailable", never as 0 MiB.
    auto figure = [](bool ok, double bytes) {
        if (!ok) return std::string("unavailable");
        char buf[32];
        std::snprintf(buf, sizeof buf, "%.1f MiB", mib(bytes));
        return std::string(buf);
    };
    const platform::ProcessMemory pm = platform::process_memory();
    if (pm.private_bytes < 0 || pm.working_set < 0) {
        static bool warned = false;
        if (!warned) RWARN("mem", "%s: process figures unavailable", platform::process_memory_error().c_str());
        warned = true;
    }
    int64_t gc_heap = il2cpp::il2cpp_gc_get_heap_size ? il2cpp::il2cpp_gc_get_heap_size() : -1;
    int64_t gc_used = il2cpp::il2cpp_gc_get_used_size ? il2cpp::il2cpp_gc_get_used_size() : -1;

    std::map<ClassID, int> count;
    size_t tex_cpu = 0, tex_dev = 0, rt_dev = 0, mesh_cpu = 0, mesh_dev = 0;
    HeapBytes mesh_native;
    const ObjectSnapshot live_objs = all_objects();
    for (Object* o : live_objs) {
        count[o->class_id]++;
        switch (o->class_id) {
            case ClassID::Texture2D: {
                auto* t = static_cast<render::Texture2D*>(o);
                tex_cpu += t->pixels.capacity();
                tex_dev += texture_device_bytes(t->tex.get());
                break;
            }
            case ClassID::RenderTexture: {
                auto* t = static_cast<render::RenderTexture*>(o);
                rt_dev += texture_device_bytes(t->color.get()) + texture_device_bytes(t->depth.get());
                break;
            }
            case ClassID::Mesh: {
                mesh_native.add(static_cast<render::Mesh*>(o)->native_bytes());
                break;
            }
            default:
                break;
        }
    }
    // Mesh data: the shared blobs (each counted once) and the geometry pool's device memory.
    render::MeshBlobStats blobs = render::mesh_blob_stats();
    mesh_cpu = blobs.data_bytes;
    render::geometry::Stats gv = render::geometry::stats(gfx::BufferKind::Vertex),
                            gi = render::geometry::stats(gfx::BufferKind::Index);
    mesh_dev = gv.used + gi.used;
    RLOG("mem",
         "%s: private %s, working set %s, GC heap %s (used %s); objects %zu: "
         "GameObject %d, MonoBehaviour %d, Mesh %d, Texture2D %d, RenderTexture %d, Material %d, Shader %d, "
         "AudioSource %d, AudioClip %d; Texture2D %.1f MiB CPU + %.1f MiB device, texture pack pages %.1f MiB device, "
         "RenderTexture %.1f MiB device, "
         "Mesh %.2f MiB CPU + %.2f MiB device; Mesh objects %.2f MiB native (%zu heap blocks, %.2f MiB with heap "
         "overhead), mesh blobs %zu (%zu uploaded), %.2f MiB with heap overhead; geometry pool %zu + %zu buffers, %.2f "
         "MiB; object tables %.2f MiB with heap overhead; device buffers %lld vertex + %lld index, %.2f MiB",
         when, figure(pm.private_bytes >= 0, double(pm.private_bytes)).c_str(), figure(pm.working_set >= 0, double(pm.working_set)).c_str(),
         figure(gc_heap >= 0, double(gc_heap)).c_str(), figure(gc_used >= 0, double(gc_used)).c_str(),
         live_objs.size(), count[ClassID::GameObject],
         count[ClassID::MonoBehaviour], count[ClassID::Mesh], count[ClassID::Texture2D], count[ClassID::RenderTexture],
         count[ClassID::Material], count[ClassID::Shader], count[ClassID::AudioSource], count[ClassID::AudioClip],
         mib(double(tex_cpu)), mib(double(tex_dev)), mib(double(render::texture_pack::resident_bytes())), mib(double(rt_dev)), mib(double(mesh_cpu)), mib(double(mesh_dev)),
         mib(double(mesh_native.requested)), mesh_native.blocks, mib(double(mesh_native.cost)), blobs.blobs,
         blobs.uploaded, mib(double(blobs.heap.cost)), gv.pages, gi.pages, mib(double(gv.capacity + gi.capacity)),
         mib(double(object_table_bytes().cost)), (long long)gfx::counters().buffers_live[0],
         (long long)gfx::counters().buffers_live[1],
         mib(double(gfx::counters().buffer_bytes_live[0] + gfx::counters().buffer_bytes_live[1])));
}

// O(1) periodic memory line during gameplay: avoids walking 150k+ live Objects, Mesh::native_bytes(),
// BlobTable slots, or mallinfo() on the game thread every 300 frames (which stalled Vita by ~300-350 ms).
// The full walk still runs at end of run, or every 300 frames when RADICAL_MEM_LOG=1 is set.
void log_memory_light(const char* when) {
    auto figure = [](bool ok, double bytes) {
        if (!ok) return std::string("unavailable");
        char buf[32];
        std::snprintf(buf, sizeof buf, "%.1f MiB", mib(bytes));
        return std::string(buf);
    };
    int64_t gc_heap = il2cpp::il2cpp_gc_get_heap_size ? il2cpp::il2cpp_gc_get_heap_size() : -1;
    int64_t gc_used = il2cpp::il2cpp_gc_get_used_size ? il2cpp::il2cpp_gc_get_used_size() : -1;
    render::geometry::Stats gv = render::geometry::stats(gfx::BufferKind::Vertex),
                            gi = render::geometry::stats(gfx::BufferKind::Index);
    RLOG("mem",
         "%s: GC heap %s (used %s); objects %zu; texture pack pages %.1f MiB device; geometry pool %zu + %zu buffers, "
         "%.2f MiB; device buffers %lld vertex + %lld index, %.2f MiB",
         when, figure(gc_heap >= 0, double(gc_heap)).c_str(), figure(gc_used >= 0, double(gc_used)).c_str(),
         live_object_count(), mib(double(render::texture_pack::resident_bytes())), gv.pages, gi.pages,
         mib(double(gv.capacity + gi.capacity)), (long long)gfx::counters().buffers_live[0],
         (long long)gfx::counters().buffers_live[1],
         mib(double(gfx::counters().buffer_bytes_live[0] + gfx::counters().buffer_bytes_live[1])));
}

bool periodic_full_memory_log() {
    static const bool on = [] {
        const char* v = std::getenv("RADICAL_MEM_LOG");
        return v && *v && std::strcmp(v, "0") != 0;
    }();
    return on;
}

void log_draws(int first, int last) {
    if (g_draw_window.empty()) return;
    double n = double(g_draw_window.size());
    double dm = 0, now = 0, dev = 0, writes = 0, bytes = 0, batches = 0, batched = 0;
    uint64_t dm_max = 0, dev_max = 0;
    for (const DrawFrame& f : g_draw_window) {
        dm += double(f.draw_mesh);
        now += double(f.draw_mesh_now);
        dev += double(f.device_draws);
        writes += double(f.buffer_writes);
        bytes += double(f.buffer_write_bytes);
        batches += double(f.batches);
        batched += double(f.batched_draws);
        dm_max = std::max(dm_max, f.draw_mesh);
        dev_max = std::max(dev_max, f.device_draws);
    }
    RLOG("stats",
         "frames %d-%d: per frame DrawMesh %.1f (max %llu), DrawMeshNow %.1f, device draws %.1f (max %llu), "
         "batches %.1f of %.1f draws, buffer writes %.1f (%.1f KiB)",
         first, last, dm / n, (unsigned long long)dm_max, now / n, dev / n, (unsigned long long)dev_max, batches / n,
         batched / n, writes / n, bytes / n / 1024.0);
    g_draw_window.clear();
}

// The record's end, and the texture pack's per-frame summary line.
void end_record() {
    if (render::texture_pack::active()) {
        if (g_load_counts.empty()) {
            RLOG("stats", "texture-pack per frame: no frame loaded a page");
        } else {
            const size_t n = g_load_counts.size();
            std::vector<float> loads = g_load_counts, loaded_ms = g_load_ms;
            float l50 = quantile(loads, 0.5), l99 = quantile(loads, 0.99), lmax = *std::max_element(loads.begin(), loads.end());
            float t50 = quantile(loaded_ms, 0.5), t99 = quantile(loaded_ms, 0.99);
            float tmax = *std::max_element(loaded_ms.begin(), loaded_ms.end());
            RLOG("stats", "texture-pack per frame: %zu of %zu frames loaded pages; among them loads p50 %.0f p99 %.0f max %.0f, "
                 "load time p50 %.2f p99 %.2f max %.2f ms", n, g_recorded_frames, l50, l99, lmax, t50, t99, tmax);
        }
    }
    if (profile::enabled() && !g_frames_path.empty()) {
        profile::log("end of run");
        std::string path = g_frames_path;
        const size_t slash = path.find_last_of("/\\");
        path = (slash == std::string::npos ? std::string() : path.substr(0, slash + 1)) + "profile.tsv";
        if (profile::write_tsv(path.c_str())) RLOG("profile", "every counter: %s", path.c_str());
        else RWARN("profile", "couldn't write %s", path.c_str());
    }
    finish_gpu_profile();
    if (!g_record.is_open() && !g_record.failed()) return;
    const bool ok = g_record.close();
    if (!ok) {
        RERROR("stats", "per-frame record %s: %s; it holds %zu frames, %zu more were not recorded", g_frames_path.c_str(),
               g_record.error().c_str(), g_record.rows_written(), g_record.rows_dropped());
    } else if (g_record.truncated()) {
        RWARN("stats", "per-frame record %s: %zu frames, then truncated at its limit: %zu more were not recorded",
              g_frames_path.c_str(), g_record.rows_written(), g_record.rows_dropped());
    } else {
        RLOG("stats", "per-frame record: %s (%zu frames)", g_frames_path.c_str(), g_record.rows_written());
    }
}

// The record is opened at the first frame's end, when the host's columns are known.
void record(const float* base, size_t n) {
    if (g_frames_path.empty()) return;
    if (!g_record_tried) {
        g_record_tried = true;
        std::vector<std::string> cols(std::begin(kColumns), std::end(kColumns));
        cols.insert(cols.end(), g_host_names.begin(), g_host_names.end());
        FrameRecord::Options opts;
        opts.async = true;
#ifdef __vita__
        // On PS Vita, flushing frames.tsv to ux0: every 2 s triggers periodic 0.65-2.0 s SD write stalls
        // that block audio and texture-pack reads. Batch ~30 s per chunk instead.
        opts.chunk_rows = 1800;
#endif
        if (!g_record.open(g_frames_path, cols, opts))
            RERROR("stats", "per-frame record %s: %s; no frames are recorded", g_frames_path.c_str(), g_record.error().c_str());
    }
    if (!g_record.recording()) {
        g_record.add(nullptr, 0);  // counted as dropped while the file is open (past its limit, or after a failure)
        return;
    }
    g_row.assign(base, base + n);
    const double t0 = platform::now();
    const size_t at = g_row.size();
    if (g_host_values) g_host_values(g_row);
    g_row.resize(at + g_host_names.size(), 0.0f);
    g_row[kBaseColumns - 1] = float((platform::now() - t0) * 1000);  // host_ms: the host's columns, not in work_ms
    switch (g_record.add(g_row.data(), g_row.size())) {
        case FrameRecord::Add::Truncated:
            RWARN("stats", "per-frame record %s: its limit of %zu frames is reached; later frames are not recorded",
                  g_frames_path.c_str(), g_record.rows_written());
            break;
        case FrameRecord::Add::Failed:
            RERROR("stats", "per-frame record %s: %s; later frames are not recorded (%zu are in the file)",
                   g_frames_path.c_str(), g_record.error().c_str(), g_record.rows_written());
            break;
        default:
            break;
    }
}

}  // namespace

void trim() {
    // Pages the frame's scenes kept past the budget go once the device can let them (texture_pack.h). It may wait for
    // the GPU, so the player calls it before it takes the frame's work time.
    const double t0 = platform::now();
    render::texture_pack::trim();
    g_trim_seconds = platform::now() - t0;
}

void frame_end(int frame, double work_seconds) {
    // Less test tooling (profile::Excluded: the screenshots), as every per-frame figure is.
    float ms = float(std::max(0.0, work_seconds - profile::frame_excluded_seconds()) * 1000.0);
    // A slow frame with the GC's used bytes before and after: a drop means a collection ran.
    int64_t gc_used = il2cpp::il2cpp_gc_get_used_size ? il2cpp::il2cpp_gc_get_used_size() : -1;
    if (ms >= kSlowMs && frame > 0 && g_slow_logged < kSlowLines) {
        g_slow_logged++;
        if (gc_used >= 0 && g_last_gc_used >= 0)
            RLOG("stats", "slow frame %d: %.1f ms; GC used %.1f to %.1f MiB%s", frame, ms, mib(double(g_last_gc_used)),
                 mib(double(gc_used)), gc_used < g_last_gc_used ? " (a collection ran)" : "");
        else
            RLOG("stats", "slow frame %d: %.1f ms; GC used unavailable", frame, ms);
    }
    if (ms >= kThreadMs && frame > 0 && g_thread_lines < kThreadLines) {
        const std::string threads = platform::thread_report();
        if (!threads.empty()) {
            g_thread_lines++;
            RLOG("stats", "slow frame %d: %s", frame, threads.c_str());
        }
    }
    g_last_gc_used = gc_used;
    collect_gpu_timings(false);
    profile::frame_end(frame, ms);
    DrawFrame t = draw_totals();
    g_draw_window.push_back({t.draw_mesh - g_draw_last.draw_mesh, t.draw_mesh_now - g_draw_last.draw_mesh_now,
                             t.device_draws - g_draw_last.device_draws, t.buffer_writes - g_draw_last.buffer_writes,
                             t.buffer_write_bytes - g_draw_last.buffer_write_bytes, t.batches - g_draw_last.batches,
                             t.batched_draws - g_draw_last.batched_draws});
    g_draw_last = t;
    // The texture pack's figures are taken every frame, so each row counts that frame alone.
    const render::texture_pack::FrameFigures tp = render::texture_pack::take_frame();
    const audio::FrameFigures au = audio::take_frame();
    g_recorded_frames++;
    if (tp.loads > 0) {
        g_load_counts.push_back(float(tp.loads));
        g_load_ms.push_back(float(tp.load_seconds * 1000));
    }
    {
        const DrawFrame& d = g_draw_window.back();
        const float row[] = {float(frame), ms, float(g_trim_seconds * 1000), float(d.draw_mesh), float(d.device_draws),
                             float(mib(double(tp.resident))), float(mib(double(tp.in_flight))), float(tp.drawn),
                             float(tp.loads), float(tp.evictions), float(tp.waits), float(tp.load_seconds * 1000),
                             float(tp.wait_seconds * 1000), float(tp.redirected), float(tp.from_source),
                             float(tp.main_loads), float(tp.preload_hits), float(tp.preload_waits),
                             float(tp.main_load_seconds * 1000), float(tp.preload_wait_seconds * 1000),
                             float(tp.preload_queued), float(tp.preloaded), float(tp.preload_wasted),
                             float(tp.preload_cancelled), float(tp.worker_seconds * 1000),
                             float(mib(double(tp.prepared_bytes))), float(tp.main_read_seconds * 1000),
                             float(tp.main_hash_seconds * 1000), float(tp.main_decode_seconds * 1000),
                             float(tp.worker_read_seconds * 1000), float(tp.worker_hash_seconds * 1000),
                             float(tp.worker_decode_seconds * 1000), float(tp.main_open_seconds * 1000),
                             float(tp.worker_open_seconds * 1000), float(tp.worker_gated_seconds * 1000),
                             float(tp.hints), float(tp.preload_promoted),
                             float(au.plays), float(au.clip_reads), float(au.opens), float(au.main_seconds * 1000),
                             float(au.start_seconds * 1000), float(au.read_seconds * 1000),
                             float(au.open_seconds * 1000), float(au.file_seconds * 1000), float(au.worker_reads),
                             float(au.worker_opens), float(au.worker_seconds * 1000), float(au.starts),
                             float(au.start_delay_max * 1000), float(au.waiting), float(au.primes),
                             float(au.out_gaps), float(au.out_gap_seconds * 1000), float(au.mix_max_seconds * 1000),
                             0.0f};
        static_assert(sizeof row / sizeof row[0] == kBaseColumns, "a value for every column");
        record(row, kBaseColumns);
        g_trim_seconds = 0;
    }
    for (int f : kStartupFrames)
        if (frame == f) {
            RLOG("stats", "start-up: frame %d ended %.0f ms after the process started", frame, platform::process_age_ms());
            profile::log(("frame " + std::to_string(frame) + " end").c_str());
        }
    if (g_window_first < 0) g_window_first = frame;
    g_window.push_back(ms);
    if (frame >= kSkipFrames) g_all.push_back(ms);
    if (int(g_window.size()) < kWindow) return;
    std::vector<float> w = g_window;
    float p50 = quantile(w, 0.5), p99 = quantile(w, 0.99), mx = *std::max_element(w.begin(), w.end());
    RLOG("stats", "frames %d-%d: work p50 %.2f p99 %.2f max %.2f ms", g_window_first, frame, p50, p99, mx);
    log_draws(g_window_first, frame);
    const std::string tag = "frame " + std::to_string(frame);
    if (periodic_full_memory_log()) log_memory(tag.c_str());
    else log_memory_light(tag.c_str());
    render::texture_pack::log_window(g_window_first, frame);
    g_window.clear();
    g_window_first = -1;
}

void run_end() {
    std::vector<float> w = g_all;
    if (!w.empty()) {
        float p50 = quantile(w, 0.5), p90 = quantile(w, 0.9), p99 = quantile(w, 0.99);
        float mx = *std::max_element(w.begin(), w.end());
        RLOG("stats", "run (frames %d on, %zu frames): work p50 %.2f p90 %.2f p99 %.2f max %.2f ms", kSkipFrames,
             w.size(), p50, p90, p99, mx);
    }
    // Where the CPU went over the run, by thread (the PS Vita only): with each one's priority and cores.
    const std::string threads = platform::thread_report(16);
    if (!threads.empty()) RLOG("stats", "run: %s", threads.c_str());
    log_memory("end of run");
    render::texture_pack::log_run_end();
    render::texture_subst::log_run_end();
    end_record();
}

void set_frames_file(const std::string& path) { g_frames_path = path; }

void set_host_frame_begin(std::function<void(int)> begin) { g_host_frame_begin = std::move(begin); }

void frame_begin(int frame) {
    profile::frame_begin();
    if (g_host_frame_begin) g_host_frame_begin(frame);
}

void set_host_columns(std::vector<std::string> names, std::function<void(std::vector<float>&)> values) {
    g_host_names = std::move(names);
    g_host_values = std::move(values);
}

}  // namespace radical::player::stats
