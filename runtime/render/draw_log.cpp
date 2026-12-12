#include "render/draw_log.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/log.h"
#include "core/object.h"
#include "player/player.h"
#include "render/objects.h"
#include "render/sprite.h"

namespace radical::render::draw_log {

bool g_on = false;

namespace {

std::string g_path;

struct Entry {
    std::string kind, object, material, shader, scene;
    int first = -1, last = -1, frames = 0;
    std::vector<std::pair<int, int>> ranges;
};

// Keyed by the renderer's and the material's instance ids: a material instanced per renderer (renderer.material) is a
// row of its own, as its renderer is.
std::unordered_map<uint64_t, size_t> g_index;
std::vector<Entry> g_entries;

std::string clean(std::string_view s) {
    std::string out(s);
    for (char& c : out)
        if (c == '\t' || c == '\n' || c == '\r') c = ' ';
    if (out.empty()) out = "-";
    return out;
}

std::string active_scene() {
    if (const player::SceneRecord* r = player::find_scene(player::active_scene_handle())) return clean(r->name);
    return "-";
}

void mark(Entry& e, int frame) {
    if (e.last == frame) return;
    e.frames++;
    if (e.first < 0) e.first = frame;
    if (!e.ranges.empty() && e.ranges.back().second + 1 == frame)
        e.ranges.back().second = frame;
    else
        e.ranges.emplace_back(frame, frame);
    e.last = frame;
}

void note_one(const char* kind, const Object* obj, const Material* mat, int frame) {
    const uint64_t key = (uint64_t(uint32_t(obj->instance_id)) << 32) | uint32_t(mat ? mat->instance_id : 0);
    auto [it, fresh] = g_index.try_emplace(key, g_entries.size());
    if (fresh) {
        Entry e;
        e.kind = kind;
        e.object = clean(obj->effective_name().view());
        e.material = mat ? clean(mat->effective_name().view()) : "-";
        e.shader = mat && mat->shader ? clean(mat->shader->effective_name().view()) : "-";
        e.scene = active_scene();
        g_entries.push_back(std::move(e));
    }
    mark(g_entries[it->second], frame);
}

}  // namespace

void init(const std::string& run_dir) {
    const char* v = std::getenv("RADICAL_DRAW_LOG");
    if (!v || !*v || std::strcmp(v, "0") == 0) return;
    g_path = std::strcmp(v, "1") == 0 ? (run_dir.empty() ? std::string() : run_dir + "/") + "draw-log.tsv"
                                       : std::string(v);
    g_on = true;
    RLOG("render", "draw log on: %s, written at the end of the run", g_path.c_str());
}

void note(const char* kind, const Object* obj, bool canvas, int frame) {
    if (!obj) return;
    if (canvas) {
        note_one(kind, obj, nullptr, frame);
        return;
    }
    const Renderer* r = static_cast<const Renderer*>(obj);
    const size_t n = r->material_count();
    if (n == 0) {
        note_one(kind, obj, nullptr, frame);
        return;
    }
    for (size_t i = 0; i < n; i++) note_one(kind, obj, r->active_material(i), frame);
}

void shutdown() {
    if (!g_on) return;
    g_on = false;
    FILE* f = std::fopen(g_path.c_str(), "wb");
    if (!f) {
        RERROR("render", "RADICAL_DRAW_LOG: cannot create %s", g_path.c_str());
        return;
    }
    std::fputs("kind\tobject\tmaterial\tshader\tscene\tfirst\tlast\tframes\tranges\n", f);
    std::string ranges;
    for (const Entry& e : g_entries) {
        ranges.clear();
        for (const auto& [a, b] : e.ranges) {
            if (!ranges.empty()) ranges += ',';
            ranges += std::to_string(a);
            if (b != a) ranges += '-' + std::to_string(b);
        }
        std::fprintf(f, "%s\t%s\t%s\t%s\t%s\t%d\t%d\t%d\t%s\n", e.kind.c_str(), e.object.c_str(), e.material.c_str(),
                     e.shader.c_str(), e.scene.c_str(), e.first, e.last, e.frames, ranges.c_str());
    }
    std::fclose(f);
    RLOG("render", "draw log: %zu renderer/material rows in %s", g_entries.size(), g_path.c_str());
    g_entries.clear();
    g_index.clear();
}

}  // namespace radical::render::draw_log
