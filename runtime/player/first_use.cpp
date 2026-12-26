// First-use loads: player/first_use.h.
#include "player/first_use.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "assets/assets.h"
#include "audio/audio.h"
#include "core/env_switch.h"
#include "core/heap_bytes.h"
#include "core/log.h"
#include "core/native_thread.h"
#include "core/object.h"
#include "core/platform.h"
#include "core/profile.h"
#include "player/player.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/scene_prewarm.h"
#include "render/shader.h"
#include "render/texture_subst.h"
#include "serialize/asset_db.h"
#include "serialize/pooled_fs.h"
#include "serialize/prefetch.h"
#include "serialize/serialized_file.h"
#include "core/mutex.h"

namespace radical::first_use {

namespace {

namespace ser = serialize;

bool is_scene_file(const ser::SerializedFile* f) {
    const std::string& n = f->name();
    return n.size() > 5 && n.compare(0, 5, "level") == 0 && n.find('/') == std::string::npos &&
           n.find('.') == std::string::npos;
}

// ---- The trace -------------------------------------------------------------------------------------------------

enum class Phase { Boot, Fill, Load, Run, Preload };
const char* phase_name(Phase p) {
    switch (p) {
        case Phase::Boot: return "boot";
        case Phase::Fill: return "fill";
        case Phase::Load: return "load";
        case Phase::Run: return "run";
        case Phase::Preload: return "preload";
    }
    return "?";
}

struct Trace {
    std::FILE* f = nullptr;
    bool tried = false;
    std::string scene;
    Phase phase = Phase::Boot;
    uint64_t seq = 0;
    int depth = 0;
    int scopes = 0;  // traced loads, texel reads and variants open on the main thread (their reads are theirs)
    size_t rows = 0;
};
Trace g_trace;

// Whether a row of `phase` is a first use: after the scene's own objects are in, outside the list's preload.
bool first_use_phase(Phase p) { return p == Phase::Load || p == Phase::Run; }

void on_read(const std::string& path, uint64_t offset, size_t len, uint64_t ns);

bool tracing() {
    if (g_trace.f) return true;
    if (g_trace.tried) return false;
    g_trace.tried = true;
    const char* path = std::getenv("RADICAL_FIRST_USE_TRACE");
    if (!path || !*path) return false;
    g_trace.f = std::fopen(path, "w");
    if (!g_trace.f) {
        RERROR("first-use", "RADICAL_FIRST_USE_TRACE=%s can't be written", path);
        return false;
    }
    std::fputs("# radical first-use trace v1\n# seq\tframe\tphase\tscene\tdepth\tkind\tfile\tpath_id\tclass\tsize\tms\tio_ms\tname\n",
               g_trace.f);
    // Every read of the loader's files: the main thread's that no traced load accounts for are rows of their own.
    ser::set_read_observer(on_read);
    RLOG("first-use", "tracing first-use loads into %s", path);
    return true;
}

std::string clean(std::string s) {
    for (char& c : s)
        if (c == '\t' || c == '\n' || c == '\r') c = ' ';
    return s;
}

void write_row(uint64_t seq, int depth, const char* kind, const std::string& file, int64_t path_id, int32_t cls,
               uint32_t size, double ms, double io_ms, const std::string& name) {
    std::fprintf(g_trace.f, "%llu\t%d\t%s\t%s\t%d\t%s\t%s\t%lld\t%d\t%u\t%.3f\t%.3f\t%s\n", (unsigned long long)seq,
                 player::state.frame_count, phase_name(g_trace.phase), clean(g_trace.scene).c_str(), depth, kind,
                 clean(file).c_str(), (long long)path_id, cls, unsigned(size), ms, io_ms, clean(name).c_str());
    // The game's frames have few rows, and a run can end without the engine's shutdown (a quit from the game's
    // code): each is written through at once. The loads' many are flushed in batches.
    if (g_trace.phase == Phase::Run || ++g_trace.rows % 256 == 0) std::fflush(g_trace.f);
}

std::string base_name(const std::string& path) {
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

// A read of the loader's files: on the main thread, after the scene's objects are in and outside every traced load,
// a row `io` (the file, the offset as the path id, the bytes as the size): a storage read on a visible frame that no
// list line names. Reads on other threads (the read-ahead worker, audio streams) and those of traced loads aren't.
void on_read(const std::string& path, uint64_t offset, size_t len, uint64_t ns) {
    // The main thread's only: the trace's state is the main thread's.
    if (!profile::on_main() || !g_trace.f || g_trace.scopes > 0 || !first_use_phase(g_trace.phase)) return;
    const double ms = double(ns) / 1e6;
    write_row(++g_trace.seq, g_trace.depth, "io", base_name(path), int64_t(offset), 0, uint32_t(len), ms, ms, "");
}

// ---- The list --------------------------------------------------------------------------------------------------

// The list stays in memory for the whole run (a scene can load again), about 20,000 lines for a game: an entry is
// 32 bytes, its file name and a variant's keywords are shared (List::files, List::keyword_sets).
struct Entry {
    int64_t path_id = 0;
    int32_t cls = 0;    // the class the routes loaded at (file, path id); 0: not recorded
    uint32_t size = 0;  // and its serialized size
    uint32_t keywords = 0;  // var: the variant's keywords (List::keyword_sets)
    uint16_t file = 0;      // List::files
    uint16_t pass = 0;      // var: the pass of the active subshader
    bool tex = false;   // the texture's texels (else the object)
    bool var = false;   // a variant of the shader object (pass, stage, keywords): materialized ahead
    bool bank = false;  // an audio bank under StreamingAssets (`file`): opened and its header table read ahead
    bool root = false;  // loaded at the top level on a route (the preload loads these; the rest come with them)
    bool in_load = false;  // P: a texture the scene's own load used on every route: read ahead, never preloaded
    gfx::Stage stage = gfx::Stage::Vertex;  // var
};
struct List {
    bool tried = false;
    std::unordered_map<std::string, std::vector<Entry>> scenes;
    std::vector<std::string> files;                      // Entry::file
    std::vector<std::vector<std::string>> keyword_sets;  // Entry::keywords
    size_t entries = 0;
};
List g_list;

const std::string& file_of(const Entry& e) { return g_list.files[e.file]; }
const std::vector<std::string>& keywords_of(const Entry& e) { return g_list.keyword_sets[e.keywords]; }

HeapBytes list_heap_bytes() {
    HeapBytes h = unordered_heap_bytes(g_list.scenes);
    for (const auto& [name, entries] : g_list.scenes) {
        h.add(string_heap_bytes(name));
        h.add(vector_heap_bytes(entries));
    }
    h.add(vector_heap_bytes(g_list.files));
    for (const std::string& f : g_list.files) h.add(string_heap_bytes(f));
    h.add(vector_heap_bytes(g_list.keyword_sets));
    for (const std::vector<std::string>& k : g_list.keyword_sets) {
        h.add(vector_heap_bytes(k));
        for (const std::string& w : k) h.add(string_heap_bytes(w));
    }
    return h;
}
size_t list_bytes() { return list_heap_bytes().cost; }

const std::vector<Entry>* list_for(const std::string& scene) {
    if (!g_list.tried) {
        g_list.tried = true;
        std::string path;
        if (const char* e = std::getenv("RADICAL_FIRST_USE"); e && *e) {
            if (std::strcmp(e, "0") == 0 || std::strcmp(e, "none") == 0) return nullptr;
            path = e;
        } else if (assets::is_open()) {
            path = ser::join_path(assets::db().data_dir(), "radical-first-use.txt");
            if (std::FILE* probe = std::fopen(path.c_str(), "rb")) std::fclose(probe);
            else return nullptr;
        } else {
            return nullptr;
        }
        std::FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) {
            RERROR("first-use", "%s can't be read", path.c_str());
            return nullptr;
        }
        size_t bad = 0;
        std::unordered_map<std::string, uint16_t> file_ids;
        std::map<std::vector<std::string>, uint32_t> keyword_ids;
        // Whole lines, however long: a variant's line carries all its keywords.
        std::string text;
        for (char buf[4096]; size_t got = std::fread(buf, 1, sizeof buf, f);) text.append(buf, got);
        for (size_t at = 0; at < text.size();) {
            size_t end = text.find('\n', at);
            if (end == std::string::npos) end = text.size();
            std::string line_s = text.substr(at, end - at);
            at = end + 1;
            char* line = line_s.data();
            size_t n = line_s.size();
            while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
            if (!n || line[0] == '#') continue;
            // scene \t kind \t file \t path_id \t flags \t class \t size \t name
            std::vector<std::string> cols;
            for (char *p = line, *tab; ; p = tab + 1) {
                tab = std::strchr(p, '\t');
                if (!tab) {
                    cols.emplace_back(p);
                    break;
                }
                cols.emplace_back(p, size_t(tab - p));
            }
            if (cols.size() < 5 || (cols[1] != "obj" && cols[1] != "tex" && cols[1] != "var" && cols[1] != "bank")) {
                bad++;
                continue;
            }
            Entry en;
            en.tex = cols[1] == "tex";
            en.var = cols[1] == "var";
            en.bank = cols[1] == "bank";
            {
                auto [fit, added] = file_ids.emplace(cols[2], uint16_t(g_list.files.size()));
                if (added) {
                    if (g_list.files.size() >= 0xffff) {
                        file_ids.erase(fit);
                        bad++;
                        continue;
                    }
                    g_list.files.push_back(cols[2]);
                }
                en.file = fit->second;
            }
            en.path_id = std::strtoll(cols[3].c_str(), nullptr, 10);
            en.root = cols[4].find('L') != std::string::npos;
            en.in_load = cols[4].find('P') != std::string::npos;
            if (cols.size() > 6) {
                en.cls = int32_t(std::strtol(cols[5].c_str(), nullptr, 10));
                en.size = uint32_t(std::strtoul(cols[6].c_str(), nullptr, 10));
            }
            if (en.var) {
                // A variant: the size column is the pass, the name "vs|ps keyword...". The shader's own size isn't
                // checked (resolve checks the class).
                if (cols.size() < 8 || en.cls != int32_t(ClassID::Shader)) {
                    bad++;
                    continue;
                }
                if (en.size > 0xffff) {
                    bad++;
                    continue;
                }
                en.pass = uint16_t(en.size);
                en.size = 0;
                std::vector<std::string> words;
                for (size_t a = 0, b; a <= cols[7].size(); a = b + 1) {
                    b = cols[7].find(' ', a);
                    if (b == std::string::npos) b = cols[7].size();
                    if (b > a) words.emplace_back(cols[7], a, b - a);
                }
                if (words.empty() || (words[0] != "vs" && words[0] != "ps")) {
                    bad++;
                    continue;
                }
                en.stage = words[0] == "vs" ? gfx::Stage::Vertex : gfx::Stage::Fragment;
                std::vector<std::string> kw(words.begin() + 1, words.end());
                auto [kit, added] = keyword_ids.emplace(std::move(kw), uint32_t(g_list.keyword_sets.size()));
                if (added) g_list.keyword_sets.push_back(kit->first);
                en.keywords = kit->second;
            }
            g_list.scenes[cols[0]].push_back(std::move(en));
            g_list.entries++;
        }
        std::fclose(f);
        for (auto& [name, entries] : g_list.scenes) entries.shrink_to_fit();
        g_list.files.shrink_to_fit();
        g_list.keyword_sets.shrink_to_fit();
        RLOG("first-use", "%s: %zu entries for %zu scenes%s, %.2f MiB", path.c_str(), g_list.entries,
             g_list.scenes.size(), bad ? " (some lines not understood)" : "", list_bytes() / 1048576.0);
    }
    auto it = g_list.scenes.find(scene);
    return it == g_list.scenes.end() || it->second.empty() ? nullptr : &it->second;
}

// The object an entry names, if the data still has it as the routes saw it: the same class and serialized size at
// (file, path id), the size for every class but Texture2D. Anything else (a list made for other data) is left to the game's own lazy load.
ser::ObjectHandle resolve(const Entry& e) {
    ser::SerializedFile* f = assets::db().file(file_of(e));
    if (!f || is_scene_file(f) || f->object_table_released()) return {};
    const ser::ObjectInfo* info = f->find(e.path_id);
    if (!info) return {};
    const ser::ObjectHandle h{f, info};
    // A Texture2D's size isn't checked: data staged with a texture substitution pack has its inline texels cut out
    // (docs/texture-subst.md), so the same texture is smaller there than in the data the routes ran on.
    const bool size_differs = e.size && h.class_id() != int32_t(ClassID::Texture2D) && f->object_size(*info) != e.size;
    if ((e.cls && h.class_id() != e.cls) || size_differs) {
        static int logged = 0;
        if (logged++ < 8)
            RWARN("first-use", "%s path id %lld: class %d, %u bytes; the list has class %d, %u bytes: left to the game",
                  file_of(e).c_str(), (long long)e.path_id, h.class_id(), unsigned(f->object_size(*info)), e.cls,
                  unsigned(e.size));
        return {};
    }
    return h;
}

// Classes whose load runs no managed code (no constructor, field initializer, OnAfterDeserialize or OnEnable) and
// reaches no object that does: only these are loaded ahead. A GameObject (a prefab) or a MonoBehaviour can carry
// scripts, so whatever else the list names is read ahead only. Fonts are left to the game.
bool preloadable_class(int32_t cls) {
    switch (cls) {
        case 21:   // Material
        case 28:   // Texture2D
        case 43:   // Mesh
        case 48:   // Shader
        case 49:   // TextAsset
        case 62:   // PhysicsMaterial2D
        case 74:   // AnimationClip
        case 89:   // Cubemap
        case 91:   // AnimatorController
        case 115:  // MonoScript (a class name)
        case 117:  // Texture3D
        case 134:  // PhysicsMaterial / PhysicMaterial
        case 213:  // Sprite
        case 221:  // AnimatorOverrideController
            return true;
        default:
            return false;
    }
}

// ---- The worker: reads a scene's listed bytes ahead ------------------------------------------------------------

struct Item {
    ser::SerializedFile* file = nullptr;  // an object's bytes, or (null) a texture's stored texels
    ser::prefetch::Range range;
    long tex_index = -1;
    uint64_t bytes = 0;
};

constexpr uint64_t kGap = 16 * 1024;        // read through gaps up to this between listed objects
constexpr uint64_t kMaxRun = 128 * 1024;    // each read at most this (a load waiting behind one waits at most that)
constexpr uint64_t kWindow = 512 * 1024;    // items read per step, between budget checks
constexpr double kLoadHead = 0.1;          // a load's own first 100 ms are left to it
constexpr int64_t kHeapReserve = int64_t(12) << 20;  // headroom kept above platform reserve (BlockCache keeps 4 MiB + 8 MiB boost)

struct Worker {
    platform::Mutex m;
    platform::WakeSignal wake;
    platform::NativeThread thread;
    std::vector<Item> job;
        bool has_job = false;
    bool job_in_load = false;  // the job runs alongside a scene's load (else after it)
    std::atomic<bool> stop{false};
    std::unordered_set<ser::SerializedFile*> files;  // every file a job read ahead (main thread)
    size_t budget = 0;         // texels read ahead (RADICAL_FIRST_USE_MIB)
    size_t object_budget = 0;  // objects read ahead
    std::atomic<uint64_t> read_bytes{0}, read_items{0};
};
Worker* g_worker = nullptr;

size_t budget_bytes() {
    const size_t mib = ser::env_count("RADICAL_FIRST_USE_MIB");
    return (mib ? mib : 8) << 20;
}

void worker_main(Worker* w) {
    for (;;) {
        std::vector<Item> items;
        uint64_t gen = 0;
        bool in_load = false;
        {
            std::unique_lock<platform::Mutex> lk(w->m);
            while (!w->has_job && !w->stop.load()) {
                lk.unlock();
                w->wake.wait();
                lk.lock();
            }
            if (w->stop.load()) return;
            items.swap(w->job);
            w->has_job = false;
            gen = ser::prefetch::generation().load();
            in_load = w->job_in_load;
        }
        // Alongside a load, start once it has run kLoadHead: a light load (a transition overlay's) is over by then and
        // never shares the card; a heavy one, the loads this overlaps, barely notices the wait.
        if (in_load) {
            const double until = platform::now() + kLoadHead;
            while (ser::prefetch::generation().load() == gen && !w->stop.load() && platform::now() < until)
                w->wake.wait_for(until - platform::now());
            if (ser::prefetch::generation().load() != gen || w->stop.load()) continue;
        }
        // Objects and texels go through queues of their own, each in list order and with its own budget: a scene's
        // texels (MiBs, some waiting for uploads the fast-memory budget defers) never hold up the small objects of
        // its ScriptableObjects, whose first use is often a few frames after the load.
        std::vector<const Item*> objects, texels;
        for (const Item& it : items) (it.file ? objects : texels).push_back(&it);
        size_t oi = 0, ti = 0;
        bool stage_open = true;  // texture_subst staging, in list order
        const double t0 = platform::now();
        size_t skipped = 0;
        while (oi < objects.size() || ti < texels.size()) {
            if (w->stop.load() || ser::prefetch::generation().load() != gen) break;
            // Room: each kind's budget, counted in what is allocated (objects' reads with the gaps they read through,
            // texels whole), and the C heap's reserve.
            const int64_t free_heap = platform::c_heap_free_bytes();
            const uint64_t heap_room = free_heap < 0 ? UINT64_MAX
                                       : free_heap > kHeapReserve ? uint64_t(free_heap - kHeapReserve) : 0;
            const size_t held_objects = ser::prefetch::held_bytes().load();
            const size_t held_texels = render::texture_subst::prefetched_bytes();
            const uint64_t object_room =
                std::min<uint64_t>(held_objects < w->object_budget ? w->object_budget - held_objects : 0, heap_room);
            const uint64_t texel_room =
                std::min<uint64_t>(held_texels < w->budget ? w->budget - held_texels : 0, heap_room);
            // The objects for one step: up to kWindow of them, halved until their planned reads (the gaps they read
            // through included) fit the room. Planned once per step, and not at all while there is no room.
            std::unordered_map<ser::SerializedFile*, std::vector<ser::prefetch::Range>> by_file;
            auto plan = [&](size_t end) {
                by_file.clear();
                for (size_t k = oi; k < end; k++) by_file[objects[k]->file].push_back(objects[k]->range);
                uint64_t total = 0;
                for (const auto& [f, rs] : by_file)
                    for (const ser::prefetch::Run& r : ser::prefetch::plan_runs(rs, kGap, kMaxRun)) total += r.size;
                return total;
            };
            size_t j = oi;
            uint64_t planned = 0;
            if (oi < objects.size() && object_room > 0) {
                uint64_t raw = 0;
                while (j < objects.size() && (j == oi || raw + objects[j]->bytes <= kWindow)) raw += objects[j++]->bytes;
                planned = plan(j);
                while (planned > object_room && j > oi + 1) planned = plan(j = oi + (j - oi) / 2);
            }
            bool objects_go = j > oi && planned <= object_room;
            if (j == oi + 1 && planned > w->object_budget) {  // one object over the whole budget: left to the loader
                oi++;
                skipped++;
                continue;
            }
            const uint64_t texel_bytes = ti < texels.size() ? texels[ti]->bytes : 0;
            if (ti < texels.size() && texel_bytes > w->budget) {  // a texture over the whole budget: left to its load
                ti++;
                skipped++;
                continue;
            }
            const bool texels_go = ti < texels.size() && texel_bytes <= texel_room;
            if (!objects_go && !texels_go) {
                // Room first from what the loader has read already.
                if (ser::prefetch::evict_used_everywhere()) continue;
                w->wake.wait_for(0.02);
                continue;
            }
            if (objects_go) {
                for (auto& [f, ranges] : by_file) w->read_bytes += f->prefetch_ranges(ranges, kGap, kMaxRun, nullptr, gen);
                w->read_items += j - oi;
                oi = j;
            }
            if (texels_go && ser::prefetch::generation().load() == gen) {
                if (render::texture_subst::prefetch_stored(texels[ti]->tex_index, gen, &stage_open))
                    w->read_bytes += texel_bytes;
                w->read_items++;
                ti++;
            }
        }
        if (ser::prefetch::generation().load() == gen && !w->stop.load())
            RLOG("first-use", "read ahead %zu objects and %zu textures in %.0f ms (%zu over the budget left to their "
                 "loads)", objects.size(), texels.size(), (platform::now() - t0) * 1000.0, skipped);
        // Then the textures read ahead but not staged for lack of room are staged in list order as first uses take
        // staged ones (render/texture_subst.h), until the next job.
        for (size_t k = 0; k < texels.size();) {
            if (w->stop.load() || ser::prefetch::generation().load() != gen) break;
            if (render::texture_subst::stage_held(texels[k]->tex_index, gen) == render::texture_subst::Stage::NoRoom) {
                w->wake.wait_for(0.1);
                continue;
            }
            k++;
        }
    }
}

Worker* worker() {
    if (!g_worker) {
        g_worker = new Worker();
        g_worker->budget = budget_bytes();
        g_worker->object_budget = std::max<size_t>(budget_bytes() / 2, kWindow * 2);
        if (!g_worker->thread.start("radical_first_use", [w = g_worker] { worker_main(w); },
                                    platform::NativeThread::kDefaultStack, platform::NativeThread::Priority::Low))
            RERROR("first-use", "the read-ahead thread can't be started");
    }
    return g_worker;
}

// Frees what was read ahead: texels but those of `keep_texels`, and serialized objects' bytes unless `keep_objects`.
void drop_read_ahead(Worker* w, const std::unordered_set<long>* keep_texels, bool keep_objects = false) {
    size_t dropped = render::texture_subst::drop_prefetched(keep_texels);
    if (!keep_objects)
        for (ser::SerializedFile* f : w->files) dropped += f->drop_prefetched();
    if (dropped) RLOG("first-use", "freed %.2f MiB read ahead for the last list", dropped / 1048576.0);
}

// Reads a scene's listed bytes on the worker. At the load's start (`complement` false): all of them, while the load
// runs. After the preload (`complement` true): only what is still to load, objects the preload held back and textures
// not uploaded; texels already read for those stay. Main thread: entries resolve here (the asset database isn't the
// worker's).
void start_read_ahead(const std::string& scene, const std::vector<Entry>& list, bool complement) {
    Worker* w = worker();
    render::texture_subst::use_device(render::device());
    std::vector<Item> items;
    items.reserve(list.size());
    std::unordered_set<long> texels;
    gfx::Device* reserve =
        complement && env_switch("RADICAL_FIRST_USE_RESERVE_BLOCK", false) ? render::device() : nullptr;
    uint64_t upload_bytes = 0;
    size_t largest = 0;
    for (const Entry& e : list) {
        if (e.var || e.bank) continue;  // made or opened at the end of the load (their reads are then)
        Item it;
        if (e.tex) {
            uint64_t bytes = 0;
            it.tex_index = render::texture_subst::find_listed(file_of(e), e.path_id, &bytes);
            if (it.tex_index < 0 || texels.count(it.tex_index)) continue;
            if (complement) {
                ser::ObjectHandle h = resolve(e);
                Object* o = h && assets::is_loaded(h) ? assets::load(h) : nullptr;
                const auto* t = o && o->class_id == ClassID::Texture2D ? static_cast<render::Texture2D*>(o) : nullptr;
                if (!keep_complement_texture(e.in_load, t)) continue;
                // Count each remaining pack entry once, using its device layout, not compressed storage.
                if (reserve && h && h.class_id() == int32_t(ClassID::Texture2D)) {
                    gfx::TextureDesc d;
                    if ((!o || (t && !t->tex && t->pack_source < 0)) &&
                        render::texture_subst::stored_desc(file_of(e), e.path_id, d.width, d.height, d.format, d.mips) &&
                        reserve->texture_supported(d)) {
                        const size_t size = reserve->texture_memory_for(d);
                        upload_bytes += size;
                        largest = std::max(largest, size);
                    }
                }
            }
            texels.insert(it.tex_index);
            it.bytes = bytes;
        } else {
            ser::ObjectHandle h = resolve(e);
            if (!h || assets::is_loaded(h)) continue;
            it.file = h.file;
            it.range.offset = h.file->object_offset(*h.info);
            it.range.size = h.file->object_size(*h.info);
            if (complement && h.file->prefetch_holds(it.range.offset, it.range.size)) continue;  // read during the load
            it.bytes = it.range.size;
            w->files.insert(h.file);
        }
        items.push_back(it);
    }
    const size_t count = items.size();
    uint64_t bytes = 0;
    for (const Item& it : items) bytes += it.bytes;
    {
        std::lock_guard<platform::Mutex> lk(w->m);
        // A new generation first: what an older job still has in flight is refused when it's published.
        ser::prefetch::generation()++;
        // After the preload the objects read during the load stay: those not loaded yet are what is still to come,
        // and the loaded ones' chunks go once room is needed (evict_used).
        drop_read_ahead(w, complement ? &texels : nullptr, complement);
        w->job.swap(items);
        w->has_job = count != 0;
        w->job_in_load = !complement;
    }
    if (count) w->wake.notify();
    if (reserve && upload_bytes) reserve->reserve_texture_uploads(upload_bytes, largest);
    RLOG("first-use", "'%s': reading ahead %zu of %zu listed objects and textures (%.2f MiB)%s", scene.c_str(), count,
         list.size(), bytes / 1048576.0, complement ? " for their first use" : " during the load");
}

// ---- The preload -----------------------------------------------------------------------------------------------

bool g_preloading = false;
std::unordered_map<int32_t, std::vector<int32_t>> g_pins;  // scene handle -> instance ids loaded ahead
std::unordered_map<std::string, double> g_load_began;       // scene -> when its load began (platform::now)

}  // namespace

void scene_load_begin(const std::string& scene) {
    // A new load, even one without a list, replaces the previous prediction.
    if (g_worker && env_switch("RADICAL_FIRST_USE_RESERVE_BLOCK", false)) {
        if (gfx::Device* dev = render::device()) dev->reserve_texture_uploads(0, 0);
    }
    g_load_began[scene] = platform::now();
    if (tracing()) {
        g_trace.scene = scene;
        g_trace.phase = Phase::Fill;
        std::fflush(g_trace.f);
    }
    if (const std::vector<Entry>* list = list_for(scene)) {
        start_read_ahead(scene, *list, false);
    } else if (g_worker) {
        // A scene without a list: the last scene's reads stop (what they read stays for its first uses, but for the
        // decoded textures staged from it, which take far more memory).
        std::lock_guard<platform::Mutex> lk(g_worker->m);
        ser::prefetch::generation()++;
        g_worker->job.clear();
        g_worker->has_job = false;
        if (const size_t staged = render::texture_subst::drop_staged())
            RLOG("first-use", "freed %.2f MiB of textures staged for the last list", staged / 1048576.0);
    }
}

void scene_objects_loaded() {
    if (g_trace.f) g_trace.phase = Phase::Load;
}

void scene_load_end(int32_t handle, const std::string& scene) {
    const std::vector<Entry>* list = list_for(scene);
    if (list && assets::is_open()) {
        static profile::Counter* const c_preload = profile::counter("scene: first-use preload");
        profile::Scope timed(c_preload);
        const double t0 = platform::now();
        // The process's memory around the preload and the variants (the Vita: the C heap's arena and what is allocated
        // in it), for the log line: what the preload keeps, and the peak a variant's decompressed segment leaves.
        const platform::ProcessMemory mem0 = platform::process_memory();
        platform::ProcessMemory mem1;
        // The preload hides in a load that is already a hitch: it takes at most as long as the scene's own load did,
        // so a light load (a transition overlay's) stays light. What doesn't fit is read ahead for its first use.
        auto began = g_load_began.find(scene);
        const double budget = began != g_load_began.end() ? std::max(0.0, t0 - began->second) : 0.0;
        const Phase was = g_trace.phase;
        if (g_trace.f) g_trace.phase = Phase::Preload;
        g_preloading = true;
        std::vector<Object*> textures;
        size_t loaded = 0, ready = 0, missing = 0, held_back = 0, over_time = 0;
        constexpr int64_t kKeepFree = int64_t(12) << 20;  // headroom kept above platform reserve (BlockCache keeps 4 MiB + 8 MiB boost)
        // The audio banks the routes first opened on a game frame: each first open reads the bank's chunk headers
        // and its FSB5 header table (a few small reads, two of them cold seeks; 7-37 ms each on the Vita). Opened
        // first: a bank the game opened already costs nothing. Their sounds' data is left to the clips.
        size_t banks = 0, banks_listed = 0;
        size_t bank_bytes = 0;
        for (const Entry& e : *list) {
            if (!e.bank || e.in_load) continue;
            banks_listed++;
            if (const int64_t free_heap = platform::c_heap_free_bytes(); free_heap >= 0 && free_heap < kKeepFree) {
                held_back++;
                continue;
            }
            size_t bytes = 0;
            if (audio::preopen_fsb5_bank(file_of(e), &bytes)) {
                banks++;
                bank_bytes += bytes;
            } else {
                missing++;
            }
        }
        for (const Entry& e : *list) {
            if (e.var || e.bank || (!e.root && !e.tex)) continue;
            // The scene's own load uses these on every route: if this load didn't, this isn't the routes' path.
            if (e.in_load) continue;
            if (platform::now() - t0 > budget) {
                over_time++;
                continue;
            }
            ser::ObjectHandle h = resolve(e);
            if (!h) {
                missing++;
                continue;
            }
            // Only classes whose load runs no game code are loaded ahead (`L` from an older list included).
            if (!preloadable_class(h.class_id())) continue;
            Object* o = nullptr;
            if (assets::is_loaded(h)) {
                ready++;
                if (e.tex) o = assets::load(h);
            } else {
                const int64_t free_heap = platform::c_heap_free_bytes();
                if (free_heap >= 0 && free_heap < kKeepFree) {
                    held_back++;
                    continue;
                }
                o = assets::load(h);
                if (o) {
                    loaded++;
                    o->preload_pinned = true;
                    g_pins[handle].push_back(o->instance_id);
                }
            }
            if (e.tex && o && o->class_id == ClassID::Texture2D) textures.push_back(o);
        }
        g_preloading = false;
        render::ScenePrewarmStats ps;
        for (size_t i = 0; i < textures.size() && platform::now() - t0 <= budget; i += 8) {
            const std::vector<Object*> some(textures.begin() + i, textures.begin() + std::min(textures.size(), i + 8));
            const render::ScenePrewarmStats s = render::prewarm_objects_textures(some, handle, /*speculative_roots=*/true);
            ps.textures_uploaded += s.textures_uploaded;
        }
        // The variants the routes first drew after the load (a material made or re-keyworded at run time, an object
        // only the preload above loaded, after the scene's shader warm-up): materialized now, grouped by shader so
        // each shader's program blob segment is read once.
        size_t variants = 0, variants_listed = 0, variants_held_back = 0;
        mem1 = platform::process_memory();
        {
            std::vector<std::pair<const render::ShaderData*, const Entry*>> wanted;
            std::vector<std::shared_ptr<render::ShaderData>> keep;
            g_preloading = true;
            for (const Entry& e : *list) {
                if (!e.var || e.in_load) continue;
                variants_listed++;
                if (platform::now() - t0 > budget) {
                    over_time++;
                    continue;
                }
                ser::ObjectHandle h = resolve(e);
                if (!h) {
                    missing++;
                    continue;
                }
                if (!assets::is_loaded(h)) {
                    const int64_t free_heap = platform::c_heap_free_bytes();
                    if (free_heap >= 0 && free_heap < kKeepFree) {
                        held_back++;
                        continue;
                    }
                }
                auto* sh = fast_object_cast<render::Shader>(assets::load(h));
                if (!sh || sh->is_destroyed() || !sh->data) continue;
                keep.push_back(sh->data);
                wanted.push_back({sh->data.get(), &e});
            }
            g_preloading = false;
            std::stable_sort(wanted.begin(), wanted.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            const render::ShaderData* prev = nullptr;
            for (const auto& [sd, e] : wanted) {
                if (sd != prev) {
                    render::release_variant_warm_cache();
                    prev = sd;
                }
                if (platform::now() - t0 > budget) {
                    over_time++;
                    continue;
                }
                // The objects' reserve before each variant too: a variant's parameters, program and its shader's
                // decompressed segment are C heap. With the heap low it is left to its first draw, as before the list.
                if (const int64_t free_heap = platform::c_heap_free_bytes(); free_heap >= 0 && free_heap < kKeepFree) {
                    RWARN_ONCE("first-use", "'%s': shader variants left to their first draw: %.1f MiB of C heap free, "
                               "under the %lld MiB the preload keeps (logged once)", scene.c_str(),
                               free_heap / 1048576.0, (long long)(kKeepFree >> 20));
                    variants_held_back++;
                    continue;
                }
                if (render::warm_variant(*sd, e->pass, e->stage, keywords_of(*e))) variants++;
            }
            render::release_variant_warm_cache();
        }
        const platform::ProcessMemory mem2 = platform::process_memory();
        g_preloading = true;  // the complement's look at textures isn't a use
        start_read_ahead(scene, *list, true);
        g_preloading = false;
        if (g_trace.f) g_trace.phase = was;
        RLOG("first-use", "'%s': loaded %zu listed objects ahead (%zu were loaded, %zu not in the data, %zu held back "
             "for the C heap, %zu past the %.0f ms of the scene's own load); %zu of %zu listed textures uploaded; "
             "%zu of %zu listed shader variants ready (%zu held back for the C heap); %zu of %zu listed audio banks "
             "open (%.1f KiB of header tables); %.2f MiB read ahead; in %.1f ms; memory (private / in use) %.1f / %.1f "
             "MiB, %.1f / %.1f before the variants, %.1f / %.1f after",
             scene.c_str(), loaded, ready, missing, held_back, over_time, budget * 1000.0, ps.textures_uploaded,
             textures.size(), variants, variants_listed, variants_held_back, banks, banks_listed, bank_bytes / 1024.0,
             (ser::prefetch::held_bytes().load() + render::texture_subst::prefetched_bytes() +
              render::texture_subst::staged_bytes()) / 1048576.0,
             (platform::now() - t0) * 1000.0, mem0.private_bytes / 1048576.0, mem0.working_set / 1048576.0,
             mem1.private_bytes / 1048576.0, mem1.working_set / 1048576.0, mem2.private_bytes / 1048576.0,
             mem2.working_set / 1048576.0);
    }
    if (g_trace.f) {
        g_trace.phase = Phase::Run;
        std::fflush(g_trace.f);
    }
}

void scene_unloaded(int32_t handle) {
    auto it = g_pins.find(handle);
    if (it == g_pins.end()) return;
    for (int32_t id : it->second)
        if (Object* o = find_object(id)) o->preload_pinned = false;
    g_pins.erase(it);
}

bool keep_complement_texture(bool in_load, const render::Texture2D* t) {
    // Destroyed, already uploaded, script-mutated, or backed by a texture pack: no stored texel read needed.
    if (t && (t->is_destroyed() || t->source_loaded || t->tex || t->pack_source >= 0)) return false;
    // P (`in_load`) textures are skipped only when the Texture2D asset itself was never loaded by
    // this scene (e.g. another route). Any already-loaded but unuploaded Texture2D — whether
    // deferred by the prewarm budget or referenced only by an inactive object/MonoBehaviour that
    // scene_prewarm skipped — keeps its read-ahead so its first draw avoids a synchronous card read.
    if (in_load) return t != nullptr;
    return true;
}

void note_used(Object* o) {
    if (!g_preloading) o->preload_pinned = false;
}

bool preloading() { return g_preloading; }

LoadScope::LoadScope(serialize::ObjectHandle h) : h_(h) {
    if (!g_trace.f && !tracing()) return;
    if (!h || is_scene_file(h.file)) return;
    on_ = true;
    seq_ = ++g_trace.seq;
    g_trace.depth++;
    g_trace.scopes++;
    t0_ = platform::now();
    io0_ = ser::this_thread_io_ns();
}

LoadScope::~LoadScope() {
    if (!on_) return;
    g_trace.depth--;
    g_trace.scopes--;
    const double ms = (platform::now() - t0_) * 1000.0;
    const double io_ms = double(ser::this_thread_io_ns() - io0_) / 1e6;
    std::string name = result_ ? std::string(result_->name.view()) : std::string();
    // "so": a ScriptableObject (a MonoBehaviour with no GameObject), whose load runs the game's code (OnEnable).
    const bool so = result_ && result_->class_id == ClassID::MonoBehaviour &&
                    static_cast<const MonoBehaviour*>(result_)->game_object == nullptr;
    write_row(seq_, g_trace.depth, so ? "so" : "obj", h_.file->name(), h_.info->path_id, h_.class_id(),
              h_.file->object_size(*h_.info), ms, io_ms, name);
}

TexelsScope::TexelsScope(const serialize::SerializedFile* file, int64_t path_id, const char* name)
    : file_(file), path_id_(path_id), name_(name) {
    if (!g_trace.f && !tracing()) return;
    if (!file || is_scene_file(file)) return;
    on_ = true;
    seq_ = ++g_trace.seq;
    g_trace.scopes++;
    t0_ = platform::now();
    io0_ = ser::this_thread_io_ns();
}

TexelsScope::~TexelsScope() {
    if (!on_) return;
    g_trace.scopes--;
    const double ms = (platform::now() - t0_) * 1000.0;
    const double io_ms = double(ser::this_thread_io_ns() - io0_) / 1e6;
    const ser::ObjectInfo* info = file_->find(path_id_);
    write_row(seq_, g_trace.depth, "tex", file_->name(), path_id_, int32_t(ClassID::Texture2D),
              info ? file_->object_size(*info) : 0, ms, io_ms, name_ ? name_ : "");
}

bool tracing_variants() { return g_trace.f != nullptr; }

VariantScope::VariantScope(const serialize::ObjectRef& shader, int pass, int stage,
                           const std::vector<std::string>& keywords)
    : shader_(shader), pass_(pass), stage_(stage), keywords_(&keywords) {
    if (!profile::on_main() || !g_trace.f || !shader || !first_use_phase(g_trace.phase)) return;
    on_ = true;
    seq_ = ++g_trace.seq;
    g_trace.scopes++;
    t0_ = platform::now();
    io0_ = ser::this_thread_io_ns();
}

VariantScope::~VariantScope() {
    if (!on_) return;
    g_trace.scopes--;
    if (!done_) return;
    const double ms = (platform::now() - t0_) * 1000.0;
    const double io_ms = double(ser::this_thread_io_ns() - io0_) / 1e6;
    // "var": the shader object, its pass (as the size) and, as the name, the stage and the variant's keywords.
    std::string name = stage_ == int(gfx::Stage::Vertex) ? "vs" : "ps";
    for (const std::string& k : *keywords_) name += " " + k;
    write_row(seq_, g_trace.depth, "var", shader_.file->name(), shader_.path_id, int32_t(ClassID::Shader),
              uint32_t(pass_), ms, io_ms, name);
}

BankScope::BankScope(const std::string& name) : name_(&name) {
    if (name.empty() || !profile::on_main() || !g_trace.f || !first_use_phase(g_trace.phase)) return;
    on_ = true;
    seq_ = ++g_trace.seq;
    g_trace.scopes++;
    t0_ = platform::now();
    io0_ = ser::this_thread_io_ns();
}

BankScope::~BankScope() {
    if (!on_) return;
    g_trace.scopes--;
    if (!done_) return;
    const double ms = (platform::now() - t0_) * 1000.0;
    const double io_ms = double(ser::this_thread_io_ns() - io0_) / 1e6;
    // "bank": the bank's path under StreamingAssets as the file, its sound count as the size.
    write_row(seq_, g_trace.depth, "bank", *name_, 0, 0, sounds_, ms, io_ms, "");
}

void shutdown() {
    ser::set_read_observer(nullptr);
    if (g_worker) {
        g_worker->stop.store(true);
        ser::prefetch::generation()++;
        g_worker->wake.notify();
        g_worker->thread.join();
        uint64_t served = 0;
        for (ser::SerializedFile* f : g_worker->files) served += f->prefetch_served();
        RLOG("first-use", "read ahead %llu items, %.2f MiB; the loader took %.2f MiB of objects from it",
             (unsigned long long)g_worker->read_items.load(), g_worker->read_bytes.load() / 1048576.0,
             served / 1048576.0);
        drop_read_ahead(g_worker, nullptr);
    }
    if (g_trace.f) {
        std::fclose(g_trace.f);
        g_trace.f = nullptr;
    }
}

HeapBytes list_memory() { return list_heap_bytes(); }

}  // namespace radical::first_use
