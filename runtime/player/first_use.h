// First-use loads: what a game loads after a scene is up, recorded on its routes and loaded ahead of time.
//
// A game loads much of its data on first use: a Resources.Load of a ScriptableObject and the sprites it names when a
// menu first opens, an attack's sprite sheet the first time an animation reaches it, a prefab the first time it is
// spawned. On the PS Vita each such load is a run of cold reads from the memory card on a visible frame (tens to
// hundreds of milliseconds). Which objects those are is the same on every run of a deterministic route, so a port
// can know them before the game runs.
//
// Record: RADICAL_FIRST_USE_TRACE=<file> writes a line for every object loaded after a scene's own objects are in
// (and for every texture whose texels are read), with the scene it is attributed to (the last scene whose load began),
// the phase, the frame, how long it took and how much of that was reading files. tools/first_use.py merges the traces
// of a port's routes into a list, which the port ships with its data.
//
// Use: RADICAL_FIRST_USE=<list> (or <data>/radical-first-use.txt when the data folder has one) names, per scene, the
// objects and textures its routes loaded after its load, in first-use order. When a listed scene's load begins, a
// worker thread starts reading their bytes (serialized objects as few long reads, texture substitution texels with
// their SHA-256 checked), so the scene's own load overlaps them. At the end of the load, in the frame that is already
// the load's hitch, the listed objects are loaded (and kept loaded until first used, through UnloadUnusedAssets) and
// the listed textures are uploaded within the speculative prewarm budget (render/scene_prewarm.h). What doesn't fit
// (C heap, fast texture memory) stays read ahead in memory, up to RADICAL_FIRST_USE_MIB (default 8) MiB, for its
// first use to decode without touching the card. Gameplay sees the same objects; only when they are loaded changes.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/heap_bytes.h"
#include "serialize/object_handle.h"

namespace radical {
class Object;
namespace render {
struct Texture2D;
}
}

namespace radical::first_use {

// The player's scene loads. begin: before the scene's own objects load (its name, as SceneManager reports it).
// objects_loaded: after them (Awake/OnEnable, prewarm and the list's preload follow). end: the load is done;
// later loads are the game's first uses. unloaded: the scene went (its unused preloads may go too).
void scene_load_begin(const std::string& scene);
void scene_objects_loaded();
void scene_load_end(int32_t handle, const std::string& scene);
void scene_unloaded(int32_t handle);

// Whether a listed texture entry (`in_load` = P flag) stays in the post-load read-ahead queue
// (`complement` pass) given the loaded Texture2D object `t` (null when the scene didn't load it).
bool keep_complement_texture(bool in_load, const render::Texture2D* t);

// Around assets::load's factory: a traced load (no-op unless RADICAL_FIRST_USE_TRACE).
class LoadScope {
public:
    explicit LoadScope(serialize::ObjectHandle h);
    ~LoadScope();
    void done(const Object* o) { result_ = o; }
    LoadScope(const LoadScope&) = delete;
    LoadScope& operator=(const LoadScope&) = delete;

private:
    serialize::ObjectHandle h_;
    const Object* result_ = nullptr;
    uint64_t seq_ = 0;
    double t0_ = 0;
    uint64_t io0_ = 0;
    bool on_ = false;
};

// Around a Texture2D's first read of its texels (render/texture.cpp).
class TexelsScope {
public:
    TexelsScope(const serialize::SerializedFile* file, int64_t path_id, const char* name);
    ~TexelsScope();
    TexelsScope(const TexelsScope&) = delete;
    TexelsScope& operator=(const TexelsScope&) = delete;

private:
    const serialize::SerializedFile* file_ = nullptr;
    int64_t path_id_ = 0;
    const char* name_ = nullptr;
    uint64_t seq_ = 0;
    double t0_ = 0;
    uint64_t io0_ = 0;
    bool on_ = false;
};

// Whether a trace is being written (RADICAL_FIRST_USE_TRACE): hot paths check this before they call in.
bool tracing_variants();

// The first-use list as held in memory (for the stats log's breakdown).
HeapBytes list_memory();

// Around a shader variant's first materialization (render/shader.cpp): the shader object, the pass of its active
// subshader, the stage (gfx::Stage) and the variant's keywords. done(): it was made (else no row).
class VariantScope {
public:
    VariantScope(const serialize::ObjectRef& shader, int pass, int stage, const std::vector<std::string>& keywords);
    ~VariantScope();
    void done() { done_ = true; }
    VariantScope(const VariantScope&) = delete;
    VariantScope& operator=(const VariantScope&) = delete;

private:
    serialize::ObjectRef shader_;
    int pass_ = 0;
    int stage_ = 0;
    const std::vector<std::string>* keywords_ = nullptr;
    uint64_t seq_ = 0;
    double t0_ = 0;
    uint64_t io0_ = 0;
    bool on_ = false;
    bool done_ = false;
};

// Around an audio bank's first open (audio/audio.cpp: an FMOD bank's FSB5 header table, read once a run). `name`: the
// bank's path under StreamingAssets ("Ghost.bank"); empty: not traced. done(): it was opened and parsed (else no row).
// A bank isn't a Unity object, so its row ("bank") names it by that path; the list's preload opens it
// (audio::preopen_fsb5_bank).
class BankScope {
public:
    explicit BankScope(const std::string& name);
    ~BankScope();
    void done(uint32_t sounds) {
        done_ = true;
        sounds_ = sounds;
    }
    BankScope(const BankScope&) = delete;
    BankScope& operator=(const BankScope&) = delete;

private:
    const std::string* name_ = nullptr;
    uint64_t seq_ = 0;
    double t0_ = 0;
    uint64_t io0_ = 0;
    uint32_t sounds_ = 0;
    bool on_ = false;
    bool done_ = false;
};

// assets::load found `o` loaded: its first use, if the list loaded it ahead (clears preload_pinned).
void note_used(Object* o);
// Whether a preload is running (its nested loads aren't uses).
bool preloading();

// Stops the worker and frees what it read (the end of a run).
void shutdown();

}  // namespace radical::first_use
