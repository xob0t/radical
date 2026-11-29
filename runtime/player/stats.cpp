// Frame and memory statistics for the log; see stats.h.
#include "player/stats.h"

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "core/log.h"
#include "core/object.h"
#include "render/geometry_pool.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "scripting/il2cpp_api.h"

namespace radical::player::stats {

namespace {

constexpr int kWindow = 300;     // frames per log line, as timing's
constexpr int kSkipFrames = 10;  // start-up frames left out of the whole-run figures

std::vector<float> g_window;  // work ms of the current window
std::vector<float> g_all;     // work ms of every frame after kSkipFrames
int g_window_first = -1;
int64_t g_last_gc_used = -1;
double g_excluded = 0;  // this frame's test-tooling seconds
int g_slow_logged = 0;
constexpr float kSlowMs = 50.0f;  // frames slower than this get their own line
constexpr int kSlowLines = 200;   // at most this many
constexpr int kStartupFrames[] = {0, 100};  // frames whose end gets a "start-up" line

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

// Milliseconds since the process was created.
double process_age_ms() {
    FILETIME created, exited, kernel, user, now;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return -1;
    GetSystemTimePreciseAsFileTime(&now);
    auto ticks = [](const FILETIME& f) { return (uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    return double(ticks(now) - ticks(created)) / 1e4;
}

double mib(double bytes) { return bytes / (1024.0 * 1024.0); }

// The q-quantile (0..1) of `v`, nearest rank; `v` is reordered.
float quantile(std::vector<float>& v, double q) {
    if (v.empty()) return 0;
    size_t k = size_t(q * double(v.size() - 1) + 0.5);
    std::nth_element(v.begin(), v.begin() + ptrdiff_t(k), v.end());
    return v[k];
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
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof pmc;
    // A figure that can't be read is logged as "unavailable", never as 0 MiB.
    auto figure = [](bool ok, double bytes) {
        if (!ok) return std::string("unavailable");
        char buf[32];
        std::snprintf(buf, sizeof buf, "%.1f MiB", mib(bytes));
        return std::string(buf);
    };
    const bool process_ok =
        GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof pmc) != 0;
    if (!process_ok) {
        static bool warned = false;
        if (!warned) RWARN("mem", "GetProcessMemoryInfo failed (%lu): process figures unavailable", GetLastError());
        warned = true;
    }
    int64_t gc_heap = il2cpp::il2cpp_gc_get_heap_size ? il2cpp::il2cpp_gc_get_heap_size() : -1;
    int64_t gc_used = il2cpp::il2cpp_gc_get_used_size ? il2cpp::il2cpp_gc_get_used_size() : -1;

    std::map<ClassID, int> count;
    size_t tex_cpu = 0, tex_dev = 0, rt_dev = 0, mesh_cpu = 0, mesh_dev = 0;
    HeapBytes mesh_native;
    for (Object* o : all_objects()) {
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
         "AudioSource %d, AudioClip %d; Texture2D %.1f MiB CPU + %.1f MiB device, RenderTexture %.1f MiB device, "
         "Mesh %.2f MiB CPU + %.2f MiB device; Mesh objects %.2f MiB native (%zu heap blocks, %.2f MiB with heap "
         "overhead), mesh blobs %zu (%zu uploaded), %.2f MiB with heap overhead; geometry pool %zu + %zu buffers, %.2f "
         "MiB; object tables %.2f MiB with heap overhead; device buffers %lld vertex + %lld index, %.2f MiB",
         when, figure(process_ok, double(pmc.PrivateUsage)).c_str(), figure(process_ok, double(pmc.WorkingSetSize)).c_str(),
         figure(gc_heap >= 0, double(gc_heap)).c_str(), figure(gc_used >= 0, double(gc_used)).c_str(),
         all_objects().size(), count[ClassID::GameObject],
         count[ClassID::MonoBehaviour], count[ClassID::Mesh], count[ClassID::Texture2D], count[ClassID::RenderTexture],
         count[ClassID::Material], count[ClassID::Shader], count[ClassID::AudioSource], count[ClassID::AudioClip],
         mib(double(tex_cpu)), mib(double(tex_dev)), mib(double(rt_dev)), mib(double(mesh_cpu)), mib(double(mesh_dev)),
         mib(double(mesh_native.requested)), mesh_native.blocks, mib(double(mesh_native.cost)), blobs.blobs,
         blobs.uploaded, mib(double(blobs.heap.cost)), gv.pages, gi.pages, mib(double(gv.capacity + gi.capacity)),
         mib(double(object_table_bytes().cost)), (long long)gfx::counters().buffers_live[0],
         (long long)gfx::counters().buffers_live[1],
         mib(double(gfx::counters().buffer_bytes_live[0] + gfx::counters().buffer_bytes_live[1])));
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

}  // namespace

void exclude(double seconds) { g_excluded += seconds; }

void frame_end(int frame, double work_seconds) {
    float ms = float(std::max(0.0, work_seconds - g_excluded) * 1000.0);
    g_excluded = 0;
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
    g_last_gc_used = gc_used;
    DrawFrame t = draw_totals();
    g_draw_window.push_back({t.draw_mesh - g_draw_last.draw_mesh, t.draw_mesh_now - g_draw_last.draw_mesh_now,
                             t.device_draws - g_draw_last.device_draws, t.buffer_writes - g_draw_last.buffer_writes,
                             t.buffer_write_bytes - g_draw_last.buffer_write_bytes, t.batches - g_draw_last.batches,
                             t.batched_draws - g_draw_last.batched_draws});
    g_draw_last = t;
    for (int f : kStartupFrames)
        if (frame == f) RLOG("stats", "start-up: frame %d ended %.0f ms after the process started", frame, process_age_ms());
    if (g_window_first < 0) g_window_first = frame;
    g_window.push_back(ms);
    if (frame >= kSkipFrames) g_all.push_back(ms);
    if (int(g_window.size()) < kWindow) return;
    std::vector<float> w = g_window;
    float p50 = quantile(w, 0.5), p99 = quantile(w, 0.99), mx = *std::max_element(w.begin(), w.end());
    RLOG("stats", "frames %d-%d: work p50 %.2f p99 %.2f max %.2f ms", g_window_first, frame, p50, p99, mx);
    log_draws(g_window_first, frame);
    log_memory(("frame " + std::to_string(frame)).c_str());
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
    log_memory("end of run");
}

}  // namespace radical::player::stats
