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
#include "render/objects.h"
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
                auto* m = static_cast<render::Mesh*>(o);
                for (const auto& c : m->channels) mesh_cpu += c.data.capacity();
                for (const auto& s : m->submeshes) mesh_cpu += s.indices.capacity() * sizeof(uint32_t);
                if (m->vb) mesh_dev += m->vb->size;
                if (m->ib) mesh_dev += m->ib->size;
                break;
            }
            default:
                break;
        }
    }
    RLOG("mem",
         "%s: private %s, working set %s, GC heap %s (used %s); objects %zu: "
         "GameObject %d, MonoBehaviour %d, Mesh %d, Texture2D %d, RenderTexture %d, Material %d, Shader %d, "
         "AudioSource %d, AudioClip %d; Texture2D %.1f MiB CPU + %.1f MiB device, RenderTexture %.1f MiB device, "
         "Mesh %.2f MiB CPU + %.2f MiB device",
         when, figure(process_ok, double(pmc.PrivateUsage)).c_str(), figure(process_ok, double(pmc.WorkingSetSize)).c_str(),
         figure(gc_heap >= 0, double(gc_heap)).c_str(), figure(gc_used >= 0, double(gc_used)).c_str(),
         all_objects().size(), count[ClassID::GameObject],
         count[ClassID::MonoBehaviour], count[ClassID::Mesh], count[ClassID::Texture2D], count[ClassID::RenderTexture],
         count[ClassID::Material], count[ClassID::Shader], count[ClassID::AudioSource], count[ClassID::AudioClip],
         mib(double(tex_cpu)), mib(double(tex_dev)), mib(double(rt_dev)), mib(double(mesh_cpu)), mib(double(mesh_dev)));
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
    if (g_window_first < 0) g_window_first = frame;
    g_window.push_back(ms);
    if (frame >= kSkipFrames) g_all.push_back(ms);
    if (int(g_window.size()) < kWindow) return;
    std::vector<float> w = g_window;
    float p50 = quantile(w, 0.5), p99 = quantile(w, 0.99), mx = *std::max_element(w.begin(), w.end());
    RLOG("stats", "frames %d-%d: work p50 %.2f p99 %.2f max %.2f ms", g_window_first, frame, p50, p99, mx);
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
