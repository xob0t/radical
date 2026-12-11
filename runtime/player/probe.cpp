// Test probes: engine APIs called through the game's own managed UnityEngine wrappers with
// il2cpp_runtime_invoke, so our icalls run exactly as the game would reach them, without
// running the game's own start-up. The checks hold for any game: no class, scene or asset names.
//
//   radical --game <dir> --probe all            (or a comma-separated list of the names below)
//
//   resources  Resources.Load(string, Type) of a TextAsset and an AudioClip from the data's
//              Resources container; type filtering, case, identity, TextAsset.bytes/text,
//              AudioClip.length, UnloadUnusedAssets + AsyncOperation.isDone
//   audio      when a clip's data is read: AudioSource.clip doesn't read a streaming clip's bank header,
//              its first Play (or AudioSource.time) does, once; a header that can't be read is read
//              once, and the clip plays nothing (the AudioSource icalls, called directly)
//   find       Object.FindObjectsByType for Camera, Transform, Behaviour, MonoBehaviour,
//              GameObject, checked against each other; Resources.FindObjectsOfTypeAll when the build has it
//   scene      the first scene as managed code sees it: each camera and script against its native
//              object and GameObject
//   settings   Time, QualitySettings and Application values from globalgamemanagers
//   prefs      PlayerPrefs set, Save, reload from the file, get, HasKey, type mismatch
//   fields     every MonoBehaviour in the data loaded, its managed fields read
//   batching   when draws may merge: the DXBC transform check on synthetic programs (accepted
//              and refused shapes), FXC-compiled ones, and the system values
//              (SV_VertexID, SV_InstanceID, SV_PrimitiveID) that forbid batching
//   png        LoadImage's PNG decoding against stb_image byte for byte, on synthetic PNGs of
//              every kind (palette, gray 1-16 bit, gray+alpha, RGB, RGBA, tRNS, Adam7)
//   mesh       the native Mesh: channels, formats, sharing, bounds, submeshes, Clear,
//              UploadMeshData (called directly: the game's metadata has no Mesh getters)
//   texture-pack  the texture pack (with --texture-pack): every frame of every source drawn from
//              the source and from its page through the device, compared (render/texture_pack_check.cpp)
//   texture-pack-synthetic  texture packs on a pack this probe makes: stand-ins, mapping, fallbacks,
//              residency and the checks, on synthetic sources (player/probe_texture_pack.cpp)
//   programs   the game's shader programs by SHA-256, for texture packs' pass declarations (programs.tsv)
//   wrappers   native objects' managed wrappers (scripting/managed.cpp): kept through incremental marking by their
//              table slots alone, one wrapper, slot and handle when threads return or bind an object at once,
//              rebinds, destruction, a full table (player/probe_wrappers.cpp)
#ifdef _WIN32
#include <windows.h>
#include <d3dcommon.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <sstream>
#include <thread>

#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "assets/scene.h"
#include "assets/settings.h"
#include "audio/audio.h"
#include "core/log.h"
#include "core/sha256.h"
#include "gfx/device.h"
#include "input/devices.h"
#include "input/input.h"
#include "player/player.h"
#include "player/report.h"
#include "player/test_calls.h"
#include "render/camera.h"
#include "render/dxbc_scan.h"
#include "render/formats.h"
#include "render/geometry_pool.h"
#include "render/image.h"
#include "render/material.h"
#include "render/program_source.h"
#include "render/renderer.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "render/texture_pack.h"
#include "render/objects.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"

namespace radical::player {

namespace {

int g_pass = 0, g_fail = 0;

void check(bool ok, const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    (ok ? g_pass : g_fail)++;
    std::string line = std::string(ok ? "PASS " : "FAIL ") + buf;
    if (ok) RLOG("probe", "%s", line.c_str());
    else RERROR("probe", "%s", line.c_str());
    report::note_probe(line);
}

void info(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    RLOG("probe", "     %s", buf);
    report::note_probe(std::string("     ") + buf);
}

// A method by name and parameter types (Cecil spelling), or null.
const MethodInfo* method(Il2CppClass* k, const char* name, std::initializer_list<const char*> params) {
    for (Il2CppClass* c = k; c; c = il2cpp::il2cpp_class_get_parent(c)) {
        void* iter = nullptr;
        while (const MethodInfo* m = il2cpp::il2cpp_class_get_methods(c, &iter)) {
            if (std::strcmp(il2cpp::il2cpp_method_get_name(m), name) != 0) continue;
            if (il2cpp::il2cpp_method_get_param_count(m) != params.size()) continue;
            uint32_t i = 0;
            bool match = true;
            for (const char* p : params)
                if (managed::type_full_name(il2cpp::il2cpp_method_get_param(m, i++)) != p) match = false;
            if (match) return m;
        }
    }
    return nullptr;
}

Il2CppClass* engine(const char* name) { return managed::find_class("UnityEngine", name); }

Il2CppObject* type_object(Il2CppClass* k) {
    return k ? il2cpp::il2cpp_type_get_object(il2cpp::il2cpp_class_get_type(k)) : nullptr;
}

// Invokes; null result (and a FAIL) on a missing method or an exception.
Il2CppObject* call(const MethodInfo* m, void* self, void** args, const char* what, bool* ok = nullptr) {
    if (ok) *ok = false;
    if (!m) {
        check(false, "%s: method not in this build", what);
        return nullptr;
    }
    Il2CppObject* r = nullptr;
    bool good = managed::invoke(m, self, args, what, &r);
    if (!good) check(false, "%s threw (see the managed exceptions in the report)", what);
    if (ok) *ok = good;
    return r;
}

template <class T>
T unbox(Il2CppObject* o) {
    T v{};
    if (o) std::memcpy(&v, il2cpp::il2cpp_object_unbox(o), sizeof v);
    return v;
}

Il2CppObject* get(Il2CppObject* obj, const char* getter) {
    if (!obj) return nullptr;
    const MethodInfo* m = method(il2cpp::il2cpp_object_get_class(obj), getter, {});
    return call(m, obj, nullptr, getter);
}

std::string str(Il2CppObject* s) { return managed::to_utf8(reinterpret_cast<Il2CppString*>(s)); }

std::string name_of(Il2CppObject* obj) { return obj ? str(get(obj, "get_name")) : std::string("null"); }

std::string class_name(Il2CppObject* obj) {
    return obj ? managed::class_full_name(il2cpp::il2cpp_object_get_class(obj)) : std::string("null");
}

// Resources.Load(string, Type).
Il2CppObject* resources_load(const std::string& path, Il2CppClass* type) {
    static const MethodInfo* m = method(engine("Resources"), "Load", {"System.String", "System.Type"});
    void* args[2] = {il2cpp::il2cpp_string_new(path.c_str()), type_object(type)};
    std::string what = "Resources.Load(\"" + path + "\", " + managed::class_full_name(type) + ")";
    return call(m, nullptr, args, what.c_str());
}

std::vector<Il2CppObject*> array_items(Il2CppObject* arr) {
    std::vector<Il2CppObject*> out;
    if (!arr) return out;
    auto* a = reinterpret_cast<Il2CppArray*>(arr);
    auto** items = static_cast<Il2CppObject**>(managed::array_data(a));
    for (uint32_t i = 0; i < il2cpp::il2cpp_array_length(a); i++) out.push_back(items[i]);
    return out;
}

std::vector<Il2CppObject*> find_objects(Il2CppClass* type, int32_t inactive, int32_t sort) {
    static const MethodInfo* m = method(engine("Object"), "FindObjectsByType",
                                        {"System.Type", "UnityEngine.FindObjectsInactive", "UnityEngine.FindObjectsSortMode"});
    void* args[3] = {type_object(type), &inactive, &sort};
    std::string what = "Object.FindObjectsByType(" + managed::class_full_name(type) + ")";
    return array_items(call(m, nullptr, args, what.c_str()));
}

// The first Resources container entry of a class.
std::string first_resource_of(int32_t class_id) {
    const serialize::unity::ResourceManager* rm = assets::db().resource_manager();
    if (!rm) return std::string();
    serialize::SerializedFile* ggm = assets::db().file("globalgamemanagers");
    for (const auto& e : rm->container) {
        serialize::ObjectHandle h = assets::db().resolve(ggm, e.object);
        if (h && h.class_id() == class_id) return e.path;
    }
    return std::string();
}

std::string upper(std::string s) {
    for (char& c : s) c = char(std::toupper((unsigned char)c));
    return s;
}

void probe_resources() {
    Il2CppClass* text_asset = engine("TextAsset");
    Il2CppClass* audio_clip = engine("AudioClip");
    Il2CppClass* object = managed::classes.object;

    // TextAsset
    std::string tpath = first_resource_of(49);
    std::vector<serialize::ObjectHandle> th = assets::db().find_resources(tpath);
    check(!tpath.empty() && !th.empty(), "Resources container has a TextAsset: \"%s\"", tpath.c_str());
    if (!th.empty()) {
        serialize::unity::TextAsset data;
        assets::db().load_into(th[0], serialize::unity::TextAsset::kFields, &data);
        Il2CppObject* ta = resources_load(tpath, text_asset);
        check(ta && class_name(ta) == "UnityEngine.TextAsset", "Load(\"%s\", TextAsset) -> %s", tpath.c_str(),
              class_name(ta).c_str());
        check(name_of(ta) == data.name, "TextAsset.name = \"%s\" (data \"%s\")", name_of(ta).c_str(), data.name.c_str());
        Il2CppObject* bytes = get(ta, "get_bytes");
        uint32_t n = bytes ? il2cpp::il2cpp_array_length(reinterpret_cast<Il2CppArray*>(bytes)) : 0;
        bool same = bytes && n == data.bytes.size() &&
                    std::memcmp(managed::array_data(reinterpret_cast<Il2CppArray*>(bytes)), data.bytes.data(), n) == 0;
        check(same, "TextAsset.bytes: %u bytes, identical to the data (%zu)", n, data.bytes.size());
        if (const MethodInfo* gt = method(text_asset, "get_text", {})) {
            std::string text = str(call(gt, ta, nullptr, "TextAsset.text"));
            info("TextAsset.text: %zu UTF-8 bytes", text.size());
        } else {
            info("TextAsset.text: getter stripped from this build");
        }
        Il2CppObject* again = resources_load(upper(tpath), object);
        check(again == ta, "Load(\"%s\", Object) is the same managed object", upper(tpath).c_str());
        Il2CppObject* wrong = resources_load(tpath, audio_clip);
        check(!wrong, "Load(\"%s\", AudioClip) -> null (type filter)", tpath.c_str());
    }

    // AudioClip
    std::string apath = first_resource_of(83);
    check(!apath.empty(), "Resources container has an AudioClip: \"%s\"", apath.c_str());
    if (!apath.empty()) {
        Il2CppObject* clip = resources_load(apath, audio_clip);
        check(clip && class_name(clip) == "UnityEngine.AudioClip", "Load(\"%s\", AudioClip) -> %s", apath.c_str(),
              class_name(clip).c_str());
        auto* native = clip ? object_from_ptr(managed::cached_ptr(clip)) : nullptr;
        auto* nc = fast_object_cast<AudioClip>(native);
        float len = unbox<float>(get(clip, "get_length"));
        check(nc && len == nc->length && len > 0, "AudioClip.length = %.6g s (data %.6g)", len, nc ? nc->length : -1.0f);
        if (nc)
            info("AudioClip '%s': %d ch, %d Hz, %lld samples (FSB5 header), load type %d, ambisonic %d, format %d, %s @%llu+%llu",
                 nc->name.c_str(), nc->channels, nc->frequency, (long long)nc->samples(), nc->load_type, nc->ambisonic,
                 nc->compression_format, nc->resource.path.c_str(), (unsigned long long)nc->resource.offset,
                 (unsigned long long)nc->resource.size);
        if (nc && nc->samples() > 0 && nc->frequency > 0) {
            double l = double(nc->samples()) / nc->frequency;
            check(std::fabs(l - nc->length) < 0.01, "samples / frequency = %.6g s matches m_Length", l);
        }
        Il2CppObject* as_object = resources_load(apath, object);
        check(as_object == clip, "Load(\"%s\", Object) is the same managed object", apath.c_str());
    }

    Il2CppObject* none = resources_load("radical/does/not/exist", object);
    check(!none, "Load of a missing path -> null");

    // UnloadUnusedAssets -> AsyncOperation, done at once.
    Il2CppObject* op = call(method(engine("Resources"), "UnloadUnusedAssets", {}), nullptr, nullptr,
                            "Resources.UnloadUnusedAssets");
    bool done = unbox<bool>(get(op, "get_isDone"));
    check(op && done, "Resources.UnloadUnusedAssets() -> %s, isDone %d", class_name(op).c_str(), done);
}

// audio: when a clip's data is read (radical#37's review). The bindings' icalls, called as the game's
// code calls them, on clips made from the data's first Resources AudioClip that nothing has read.
void probe_audio() {
    const serialize::unity::ResourceManager* rm = assets::db().resource_manager();
    serialize::SerializedFile* ggm = assets::db().file("globalgamemanagers");
    AudioClip* data_clip = nullptr;
    for (size_t i = 0; rm && i < rm->container.size() && !data_clip; i++) {
        serialize::ObjectHandle h = assets::db().resolve(ggm, rm->container[i].object);
        if (h && h.class_id() == 83) data_clip = fast_object_cast<AudioClip>(assets::load(h));
    }
    check(data_clip && !data_clip->resource.empty(), "the data's Resources have an AudioClip with a bank");
    if (!data_clip || data_clip->resource.empty()) return;
    auto icall = [](const char* name) -> void* {
        const auto& all = icalls::all();
        for (size_t i = 0; i < all.size(); i++)
            if (all[i].name == name && all[i].kind == icalls::Kind::Implemented) return icalls::implementation(i);
        return nullptr;
    };
    auto set_resource = reinterpret_cast<void (*)(intptr_t, intptr_t)>(
        icall("UnityEngine.AudioSource::set_resource_Injected(System.IntPtr,System.IntPtr)"));
    auto play = reinterpret_cast<void (*)(intptr_t, uint64_t)>(
        icall("UnityEngine.AudioSource::PlayHelper_Injected(System.IntPtr,System.UInt64)"));
    auto set_time = reinterpret_cast<void (*)(intptr_t, float)>(
        icall("UnityEngine.AudioSource::set_time_Injected(System.IntPtr,System.Single)"));
    auto stop = reinterpret_cast<void (*)(intptr_t, bool)>(icall("UnityEngine.AudioSource::Stop_Injected(System.IntPtr,System.Boolean)"));
    auto is_playing = reinterpret_cast<bool (*)(intptr_t)>(icall("UnityEngine.AudioSource::get_isPlaying_Injected(System.IntPtr)"));
    check(set_resource && play && set_time && stop && is_playing, "the AudioSource icalls are bound");
    if (!set_resource || !play || !set_time || !stop || !is_playing) return;
    // A clip that loads in the background, loaded before any audio call: loading it doesn't start the engine,
    // so a frame-driven run (a WAV) starts its clock where it did before (radical#40's review). Its data waits for
    // the engine, which then has it read.
    auto* background = new AudioClip();  // kept for the run, as the clips below
    background->name = "probe background clip";
    background->load_type = 1;  // CompressedInMemory
    background->preload_audio_data = true;
    background->load_in_background = true;
    background->channels = data_clip->channels;
    background->frequency = data_clip->frequency;
    background->length = data_clip->length;
    background->resource = data_clip->resource;
    // A streaming clip with preloadAudioData loaded before any audio call: nothing of it is made or read until the
    // engine starts (whether the run is frame-driven isn't known yet), then it is primed.
    auto* preloaded = new AudioClip();
    preloaded->name = "probe preloaded streaming clip";
    preloaded->load_type = 2;  // Streaming
    preloaded->preload_audio_data = true;
    preloaded->channels = data_clip->channels;
    preloaded->frequency = data_clip->frequency;
    preloaded->length = data_clip->length;
    preloaded->resource = data_clip->resource;
    bool preloaded_early = false;
    if (!audio::started()) {
        audio::clip_loaded(background);
        check(!audio::started() && audio::clip_audio_read(background),
              "a loadInBackground clip loaded before any audio call doesn't start the audio engine");
        audio::clip_loaded(preloaded);
        preloaded_early = true;
        check(!audio::started() && !audio::clip_audio_read(preloaded),
              "a streaming clip with preloadAudioData loaded before any audio call: nothing made, nothing read, no engine");
    }
    if (!audio::mixer()) {
        check(false, "audio: a mixer (RADICAL_AUDIO=null gives one)");
        return;
    }
    std::vector<std::unique_ptr<Object>> own;
    // A streaming clip of the data clip's bank, read by nothing yet; `offset_by` moves its bank (1: no
    // FSB5 header there).
    auto streaming_clip = [&](const char* name, uint64_t offset_by) {
        // Kept for the run: the audio engine keys what it read by the clip's address.
        auto* c = new AudioClip();
        c->name = name;
        c->load_type = 2;  // Streaming
        c->channels = data_clip->channels;
        c->frequency = data_clip->frequency;
        c->length = data_clip->length;
        c->resource = data_clip->resource;
        c->resource.offset += offset_by;
        return c;
    };
    auto source = [&] {
        auto* s = new audio::AudioSourceComponent();
        own.emplace_back(s);
        return s;
    };
    auto ptr = [](Object* o) { return intptr_t(o); };
    // The mixer's loader reads streaming clips: wait (up to 2 s) for what it does.
    auto settles = [](const std::function<bool()>& done) {
        for (int i = 0; i < 400 && !done(); i++) {
            audio::mixer()->collect();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return done();
    };
    AudioClip *a = streaming_clip("probe clip A", 0), *b = streaming_clip("probe clip B", 0),
              *bad = streaming_clip("probe clip with no bank", 1), *timed = streaming_clip("probe clip C", 0);
    audio::AudioSourceComponent *s = source(), *t = source(), *u = source();

    uint64_t reads = audio::clip_audio_reads();
    set_resource(ptr(s), ptr(a));
    check(!audio::clip_audio_read(a) && audio::clip_audio_reads() == reads,
          "AudioSource.clip = a streaming clip: its bank header isn't read");
    play(ptr(s), 0);
    check(audio::clip_audio_read(a) && audio::clip_audio_reads() == reads + 1 && is_playing(ptr(s)),
          "its first Play makes its data (once; the mixer's loader reads it) and plays");
    {
        const std::shared_ptr<const audio::ClipAudio> data = audio::clip_audio(a);
        check(data && settles([&] { return data->ready(); }) && data->read_ahead_bytes() > 0,
              "the loader reads its bank's header with the start of its sound (%llu bytes kept)",
              (unsigned long long)(data ? data->read_ahead_bytes() : 0));
    }
    stop(ptr(s), true);
    play(ptr(s), 0);
    check(audio::clip_audio_reads() == reads + 1 && is_playing(ptr(s)), "Stop, then Play again: not read again, and plays");
    set_resource(ptr(s), ptr(b));
    check(!is_playing(ptr(s)) && !audio::clip_audio_read(b) && audio::clip_audio_reads() == reads + 1,
          "another clip assigned while it plays: the source stops (as Unity's does), and the new clip isn't read");
    play(ptr(s), 0);
    check(audio::clip_audio_read(b) && is_playing(ptr(s)), "Play: the new clip is read and plays");
    set_resource(ptr(s), ptr(a));
    play(ptr(s), 0);
    check(audio::clip_audio_reads() == reads + 2 && is_playing(ptr(s)), "the first clip again: read already, not again");
    stop(ptr(s), true);
    set_resource(ptr(s), 0);
    play(ptr(s), 0);
    check(!is_playing(ptr(s)), "AudioSource.clip = null: Play plays nothing");

    reads = audio::clip_audio_reads();
    set_resource(ptr(t), ptr(bad));
    play(ptr(t), 0);
    check(audio::clip_audio_read(bad) && audio::clip_audio_reads() == reads + 1 &&
              settles([&] { return !is_playing(ptr(t)); }),
          "a clip whose bank header can't be read: its Play has it read once, the error is logged, and its voice "
          "ends without a sound");
    play(ptr(t), 0);
    set_resource(ptr(t), ptr(a));
    set_resource(ptr(t), ptr(bad));
    play(ptr(t), 0);
    check(audio::clip_audio_reads() == reads + 1 && !is_playing(ptr(t)),
          "its later Plays, on that source or after the clip is assigned again, don't read it again (the failure is kept)");

    if (audio::clip_audio_read(background)) {
        const std::shared_ptr<const audio::ClipAudio> data = audio::clip_audio(background);
        check(data && settles([&] { return data->ready(); }) && data->memory_bytes() > 0,
              "and once the engine has started, its data is read (%llu bytes in memory)",
              (unsigned long long)(data ? data->memory_bytes() : 0));
    }

    // preloadAudioData on a streaming clip: primed on the loader (real-time runs), so its first Play reads nothing.
    {
        const bool frame_driven = std::getenv("RADICAL_AUDIO_CLOCK") && std::string(std::getenv("RADICAL_AUDIO_CLOCK")) == "frames";
        const char* prime_env = std::getenv("RADICAL_AUDIO_PRIME");
        const bool priming = !frame_driven && !(prime_env && *prime_env == '0');
        AudioClip* late = streaming_clip("probe preloaded clip, loaded after the engine", 0);
        late->preload_audio_data = true;
        const size_t waiting_before = audio::primes_waiting();
        const uint64_t queued_before = audio::mixer() ? audio::mixer()->prime_stats().queued : 0;
        audio::clip_loaded(late);
        if (priming)
            // As the clips loaded before the engine: it waits for a frame's end (0.5 ms of them a frame, from 1 s after
            // the engine's start), and nothing of it is made or queued at its load (radical#42 review).
            check(audio::primes_waiting() == waiting_before + 1 && !audio::clip_audio_read(late) &&
                      audio::mixer()->prime_stats().queued == queued_before,
                  "a streaming clip with preloadAudioData loaded after the engine's start: it waits for a frame's end "
                  "(%llu waiting), nothing made or queued at its load", (unsigned long long)audio::primes_waiting());
        for (AudioClip* c : {preloaded, late}) {
            if (c == preloaded && !preloaded_early) continue;
            // Primes waiting since the engine's start are handed to the mixer at frames' ends (audio::end_frame).
            for (int i = 0; i < 400 && !audio::clip_audio_read(c); i++) {
                audio::end_frame(0);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            const bool made = audio::clip_audio_read(c);
            const std::shared_ptr<const audio::ClipAudio> data = made ? audio::clip_audio(c) : nullptr;
            const bool primed = data && settles([&] { return data->ready(); }) && data->primed();
            if (priming || (!frame_driven && made))
                check(primed && data->read_ahead_bytes() > 0,
                      "%s: primed by the loader (%llu bytes of its start kept), no Play needed", c->name.c_str(),
                      (unsigned long long)(data ? data->read_ahead_bytes() : 0));
            else
                info("%s: not primed (frame-driven, or RADICAL_AUDIO_PRIME=0)", c->name.c_str());
        }
        if (priming) {
            audio::AudioSourceComponent* v = source();
            reads = audio::clip_audio_reads();
            set_resource(ptr(v), ptr(late));
            play(ptr(v), 0);
            const bool sounds = settles([&] { return audio::mixer()->waiting() == 0; });
            check(audio::clip_audio_reads() == reads && is_playing(ptr(v)) && sounds,
                  "its first Play: read already, not again, and its voice doesn't wait for data");
            stop(ptr(v), true);
        }
    }

    reads = audio::clip_audio_reads();
    set_resource(ptr(u), ptr(timed));
    set_time(ptr(u), 0.5f);
    check(audio::clip_audio_read(timed) && audio::clip_audio_reads() == reads + 1 && !is_playing(ptr(u)),
          "AudioSource.time set on a clip not yet read: its data is made then (the clip's frequency converts the "
          "time), and nothing plays");
    const int64_t preset = audio::mixer()->position(u->source);
    play(ptr(u), 0);
    const int64_t at_play = audio::mixer()->position(u->source);
    check(audio::clip_audio_reads() == reads + 1 && is_playing(ptr(u)), "and Play plays it, without reading it again");
    check(preset > 0 && at_play >= preset,
          "its position right after the Play, before the voice has its data: %lld, the preset %lld (not 0)",
          (long long)at_play, (long long)preset);
    stop(ptr(u), true);
    for (auto* x : {s, t, u}) stop(ptr(x), true);
    audio::mixer()->collect();
}

// FindObjectsByType's results against each other and the native objects: no game-specific counts.
void probe_find() {
    std::vector<Il2CppObject*> cams = find_objects(managed::classes.camera, 0, 1);
    std::string names;
    bool cams_ok = true;
    for (Il2CppObject* c : cams) {
        names += (names.empty() ? "" : ", ") + name_of(c);
        cams_ok = cams_ok && object_cast<Camera>(managed::cached_ptr(c));
    }
    check(cams_ok, "FindObjectsByType(Camera): %zu, each a native Camera: %s", cams.size(), names.c_str());
    const size_t transforms = find_objects(managed::classes.transform, 0, 0).size();
    const size_t game_objects = find_objects(managed::classes.game_object, 0, 0).size();
    check(transforms == game_objects, "FindObjectsByType: one Transform per active GameObject (%zu, %zu)", transforms,
          game_objects);
    std::vector<Il2CppObject*> scripts = find_objects(managed::classes.mono_behaviour, 0, 0);
    bool scripts_ok = true;
    for (Il2CppObject* mb : scripts)
        scripts_ok = scripts_ok && object_cast<MonoBehaviour>(managed::cached_ptr(mb)) && class_name(mb) != "null";
    check(scripts_ok, "FindObjectsByType(MonoBehaviour): %zu, each a native MonoBehaviour with its class", scripts.size());
    const size_t behaviours = find_objects(managed::classes.behaviour, 0, 0).size();
    check(behaviours >= scripts.size() + cams.size(), "FindObjectsByType(Behaviour): %zu, at least the %zu cameras and %zu scripts",
          behaviours, cams.size(), scripts.size());
    check(find_objects(engine("TextAsset"), 1, 0).empty(), "FindObjectsByType(TextAsset): no assets");

    const MethodInfo* all = method(engine("Resources"), "FindObjectsOfTypeAll", {"System.Type"});
    if (all) {
        void* args[1] = {type_object(managed::classes.camera)};
        size_t n = array_items(call(all, nullptr, args, "Resources.FindObjectsOfTypeAll(Camera)")).size();
        check(n >= cams.size(), "Resources.FindObjectsOfTypeAll(Camera): %zu, at least the %zu active ones", n, cams.size());
    } else {
        info("Resources.FindObjectsOfTypeAll: stripped from this build (no managed method, no icall)");
    }
}

// The first scene as managed code sees it, against the native objects: each camera's depth and
// GameObject, each script's GameObject and component list.
void probe_scene() {
    std::vector<Il2CppObject*> cams = find_objects(managed::classes.camera, 0, 1);
    for (Il2CppObject* cam : cams) {
        auto* native = object_cast<Camera>(managed::cached_ptr(cam));
        const std::string name = name_of(cam);
        float depth = unbox<float>(get(cam, "get_depth"));
        Il2CppObject* go = get(cam, "get_gameObject");
        auto* go_native = object_cast<GameObject>(managed::cached_ptr(go));
        check(native && depth == native->depth && go_native && native->game_object == go_native,
              "camera '%s': depth %g, on its own GameObject", name.c_str(), depth);
        if (native)
            info("camera '%s': ortho size %g, clear %d, mask 0x%x", name.c_str(), native->orthographic_size,
                 native->clear_flags, native->culling_mask);
    }
    for (Il2CppObject* mb : find_objects(managed::classes.mono_behaviour, 0, 0)) {
        auto* native = object_cast<MonoBehaviour>(managed::cached_ptr(mb));
        Il2CppObject* go = get(mb, "get_gameObject");
        auto* go_native = object_cast<GameObject>(managed::cached_ptr(go));
        bool listed = false;
        if (go_native)
            for (Component* c : go_native->components) listed |= c == native;
        check(native && go_native && listed && !go_native->components.empty() &&
                  go_native->components[0] == go_native->transform(),
              "%s on '%s' (tag %s): listed among its %zu components, Transform first", class_name(mb).c_str(),
              name_of(go).c_str(), go_native ? go_native->tag().c_str() : "?", go_native ? go_native->components.size() : 0);
    }
}

void probe_settings() {
    const assets::Settings& s = assets::settings();
    float fdt = unbox<float>(call(method(engine("Time"), "get_fixedDeltaTime", {}), nullptr, nullptr, "Time.fixedDeltaTime"));
    check(std::fabs(fdt - float(s.fixed_delta_time)) < 1e-9f && fdt > 0,
          "Time.fixedDeltaTime = %.9g (TimeManager RationalTime: %.4f Hz)", fdt, 1.0 / fdt);
    float ts = unbox<float>(call(method(engine("Time"), "get_timeScale", {}), nullptr, nullptr, "Time.timeScale"));
    check(ts == s.time_scale, "Time.timeScale = %g", ts);
    int32_t cs = unbox<int32_t>(
        call(method(engine("QualitySettings"), "get_activeColorSpace", {}), nullptr, nullptr, "QualitySettings.activeColorSpace"));
    check(cs == s.active_color_space, "QualitySettings.activeColorSpace = %d (%s)", cs, cs == 1 ? "Linear" : "Gamma");
    std::string pdp = str(call(method(engine("Application"), "get_persistentDataPath", {}), nullptr, nullptr,
                               "Application.persistentDataPath"));
    check(pdp == state.persistent_data_path && pdp.find("/sandbox/") != std::string::npos,
          "Application.persistentDataPath = %s", pdp.c_str());
    int32_t w = unbox<int32_t>(call(method(engine("Screen"), "get_width", {}), nullptr, nullptr, "Screen.width"));
    int32_t h = unbox<int32_t>(call(method(engine("Screen"), "get_height", {}), nullptr, nullptr, "Screen.height"));
    // Unity's rule: Windowed starts at PlayerSettings' default size, full-screen modes at the
    // desktop's (fitted to the work area when the window is shown).
    if (s.fullscreen_mode == 3)
        check(w == s.default_screen_width && h == s.default_screen_height, "Screen = %dx%d (PlayerSettings default)", w, h);
    else
        check(w == state.screen_width && h == state.screen_height && w >= s.default_screen_width / 2,
              "Screen = %dx%d (full-screen mode %d: the desktop's size)", w, h, s.fullscreen_mode);
    info("product '%s' by '%s'; vSyncCount %d (quality '%s'); maximumDeltaTime %g; %zu input axes",
         s.product_name.c_str(), s.company_name.c_str(), s.vsync_count, s.quality_name.c_str(), s.maximum_delta_time,
         s.input_axes.size());
}

void probe_prefs() {
    Il2CppClass* pp = engine("PlayerPrefs");
    const std::string ikey = "radical.probe.int", fkey = "radical.probe.float", skey = "radical probe string";
    const std::string svalue = "Hasta la vista, baby \xc3\xa9 100%";
    int32_t iv = 1234567;
    float fv = 0.1f;
    {
        void* a[2] = {il2cpp::il2cpp_string_new(ikey.c_str()), &iv};
        call(method(pp, "SetInt", {"System.String", "System.Int32"}), nullptr, a, "PlayerPrefs.SetInt");
        void* b[2] = {il2cpp::il2cpp_string_new(fkey.c_str()), &fv};
        call(method(pp, "SetFloat", {"System.String", "System.Single"}), nullptr, b, "PlayerPrefs.SetFloat");
        void* c[2] = {il2cpp::il2cpp_string_new(skey.c_str()), il2cpp::il2cpp_string_new(svalue.c_str())};
        call(method(pp, "SetString", {"System.String", "System.String"}), nullptr, c, "PlayerPrefs.SetString");
        call(method(pp, "Save", {}), nullptr, nullptr, "PlayerPrefs.Save");
    }
    std::FILE* f = std::fopen(state.prefs_path.c_str(), "rb");
    check(f != nullptr, "PlayerPrefs file written: %s", state.prefs_path.c_str());
    if (f) std::fclose(f);
    reload_player_prefs();
    int32_t def = -1;
    float fdef = -1;
    void* gi[2] = {il2cpp::il2cpp_string_new(ikey.c_str()), &def};
    int32_t ri = unbox<int32_t>(call(method(pp, "GetInt", {"System.String", "System.Int32"}), nullptr, gi, "PlayerPrefs.GetInt"));
    check(ri == iv, "after reload: GetInt = %d", ri);
    void* gf[2] = {il2cpp::il2cpp_string_new(fkey.c_str()), &fdef};
    float rf = unbox<float>(call(method(pp, "GetFloat", {"System.String", "System.Single"}), nullptr, gf, "PlayerPrefs.GetFloat"));
    check(rf == fv, "after reload: GetFloat = %.9g (exact)", rf);
    void* gs[2] = {il2cpp::il2cpp_string_new(skey.c_str()), il2cpp::il2cpp_string_new("default")};
    std::string rs = str(call(method(pp, "GetString", {"System.String", "System.String"}), nullptr, gs, "PlayerPrefs.GetString"));
    check(rs == svalue, "after reload: GetString = \"%s\"", rs.c_str());
    void* hk[1] = {il2cpp::il2cpp_string_new(ikey.c_str())};
    bool has = unbox<bool>(call(method(pp, "HasKey", {"System.String"}), nullptr, hk, "PlayerPrefs.HasKey"));
    void* hn[1] = {il2cpp::il2cpp_string_new("radical.probe.missing")};
    bool has_missing = unbox<bool>(call(method(pp, "HasKey", {"System.String"}), nullptr, hn, "PlayerPrefs.HasKey"));
    check(has && !has_missing, "HasKey: set key %d, missing key %d", has, has_missing);
    void* gm[2] = {il2cpp::il2cpp_string_new(fkey.c_str()), &def};
    int32_t mismatch = unbox<int32_t>(call(method(pp, "GetInt", {"System.String", "System.Int32"}), nullptr, gm, "PlayerPrefs.GetInt"));
    check(mismatch == def, "GetInt of a float key -> the default (%d)", mismatch);
}

// Every MonoBehaviour in the data, loaded and its managed fields read.
void probe_fields() {
    assets::set_keep_field_results(true);
    assets::db().discover();
    for (serialize::SerializedFile* f : assets::db().files()) {
        for (const serialize::ObjectInfo& o : f->objects()) {
            if (f->object_class_id(o) != 114) continue;
            Object* obj = assets::load(serialize::ObjectHandle{f, &o});
            const assets::FieldReadResult* fr = assets::field_result(obj);
            std::string cls = obj && obj->managed_class ? managed::class_full_name(obj->managed_class) : "?";
            if (!fr) {
                check(false, "%s path id %lld: no field read (%s)", f->name().c_str(), (long long)o.path_id, cls.c_str());
                continue;
            }
            serialize::unity::MonoBehaviour mb;
            size_t size = assets::db().load(serialize::ObjectHandle{f, &o}, mb) ? mb.raw.size() : 0;
            std::string where = f->name() + " path id " + std::to_string(o.path_id) + " " + cls;
            if (fr->complete)
                check(true, "%s: %zu fields, all %zu bytes consumed: %s", where.c_str(), fr->fields, size, fr->summary.c_str());
            else
                info("%s: stopped after %zu fields at byte %zu of %zu: %s", where.c_str(), fr->fields, fr->consumed, size,
                     fr->error.c_str());
            if (fr->fields) info("  read: %s", fr->summary.c_str());
        }
    }
}

}  // namespace

// The input latch: edges and held state per frame, for keys, mouse and joystick buttons.
static void probe_input() {
    namespace in = radical::input;
    int f = 100000;  // frame numbers no input script uses
    auto latch = [&] { in::begin_frame(f++, 1.0f / 60); };
    auto state = [](int k) {
        return std::string(in::get_key(k) ? "K" : "-") + (in::get_key_down(k) ? "D" : "-") + (in::get_key_up(k) ? "U" : "-");
    };
    const int z = in::keycode_from_enum_name("Z");
    const int j1b0 = in::keycode_from_enum_name("Joystick1Button0");
    const int jb0 = in::keycode_from_enum_name("JoystickButton0");
    const int m0 = in::key::Mouse0;
    in::reset_input_axes();
    latch();
    // Pressed and released between two latches: Down and Up in the same frame, not held.
    in::key_event(z, true);
    in::key_event(z, false);
    latch();
    check(state(z) == "-DU", "key down+up in one frame: %s (want -DU)", state(z).c_str());
    latch();
    check(state(z) == "---", "the frame after: %s (want ---)", state(z).c_str());
    // Held across frames: Down once, then held, then Up once.
    in::key_event(z, true);
    latch();
    check(state(z) == "KD-", "key pressed: %s (want KD-)", state(z).c_str());
    latch();
    check(state(z) == "K--", "key still held: %s (want K--)", state(z).c_str());
    // Released and pressed again between two latches: both edges, still held.
    in::key_event(z, false);
    in::key_event(z, true);
    latch();
    check(state(z) == "KDU", "key up+down in one frame: %s (want KDU)", state(z).c_str());
    in::key_event(z, false);
    latch();
    check(state(z) == "--U", "key released: %s (want --U)", state(z).c_str());
    // Mouse and joystick buttons go through the same edges.
    in::key_event(m0, true);
    in::key_event(m0, false);
    in::joystick_connect(1, "probe pad");
    in::joystick_button(1, 0, true);
    in::joystick_button(1, 0, false);
    latch();
    check(in::get_mouse_button_down(0) && in::get_mouse_button_up(0) && !in::get_mouse_button(0),
          "mouse button down+up in one frame: %s", state(m0).c_str());
    check(state(j1b0) == "-DU" && state(jb0) == "-DU", "joystick button down+up in one frame: %s / any %s",
          state(j1b0).c_str(), state(jb0).c_str());
    // Focus loss releases held keys with an Up edge.
    in::key_event(z, true);
    latch();
    in::release_all();
    latch();
    check(state(z) == "--U", "release_all: %s (want --U)", state(z).c_str());
    in::joystick_connect(1, "");
    // The window's message path: WM_KEYDOWN/WM_KEYUP for VK_ESCAPE posted to the (hidden)
    // window go through window_proc, the input hook and the virtual-key map, like a real press.
    const int esc = in::keycode_from_enum_name("Escape");
    if (gfx::device() && gfx::native_window()) {
        bool posted = in::post_key_message(esc, true) && in::post_key_message(esc, false);
        latch();
        check(posted && state(esc) == "-DU", "VK_ESCAPE down+up through the window: %s (want -DU)", state(esc).c_str());
        in::post_key_message(esc, true);
        latch();
        check(state(esc) == "KD-", "VK_ESCAPE held through the window: %s (want KD-)", state(esc).c_str());
        in::post_key_message(esc, false);
        latch();
        check(state(esc) == "--U", "VK_ESCAPE released through the window: %s (want --U)", state(esc).c_str());
        const int rshift = in::keycode_from_enum_name("RightShift"), kenter = in::keycode_from_enum_name("KeypadEnter");
        in::post_key_message(rshift, true);
        in::post_key_message(kenter, true);
        latch();
        check(state(rshift) == "KD-" && state(kenter) == "KD-" && !in::get_key(in::keycode_from_enum_name("LeftShift")) &&
                  !in::get_key(in::keycode_from_enum_name("Return")),
              "RightShift and KeypadEnter through the window keep their side: %s %s", state(rshift).c_str(),
              state(kenter).c_str());
        in::post_key_message(rshift, false);
        in::post_key_message(kenter, false);
    } else {
        check(false, "no window for the message-path input checks");
    }
    in::reset_input_axes();
    latch();
}


// The native Mesh against Unity's semantics, directly (a stripped game's metadata may keep only the Mesh
// icalls it uses, so the getters can't be reached through managed code here).
void probe_mesh() {
    using render::Mesh;
    using render::MeshBlob;
    using gfx::AttribFormat;
    const size_t blobs_before = render::mesh_blob_stats().blobs;
    const float pos[12] = {1, 1, 0, 1, -1, 0, -1, 1, 0, -1, -1, 0};
    const float uv[8] = {1, 1, 1, 0, 0, 1, 0, 0};
    const uint32_t tri[6] = {0, 1, 2, 2, 1, 3};
    auto bytes = [](const void* p) { return static_cast<const uint8_t*>(p); };
    auto floats = [](const std::vector<uint8_t>& v) {
        std::vector<float> f(v.size() / 4);
        std::memcpy(f.data(), v.data(), f.size() * 4);
        return f;
    };

    auto* a = new Mesh();
    check(a->vertex_count() == 0 && a->submesh_count() == 1 && !a->indices(0) && !a->has_channel(0),
          "mesh: a new mesh is empty (one empty submesh, as Unity's)");
    a->set_channel(0, AttribFormat::Float32, 3, bytes(pos), 4, true);
    a->set_channel(4, AttribFormat::Float32, 2, bytes(uv), 4);
    a->set_indices(-1, 0, tri, 6, true, 0);
    check(a->vertex_count() == 4 && a->has_channel(0) && a->has_channel(4) && !a->has_channel(1) && a->submesh_count() == 1,
          "mesh: vertices, uv and triangles set (4 vertices, 1 submesh)");
    check(a->center.x == 0 && a->center.y == 0 && a->extents.x == 1 && a->extents.y == 1 && a->extents.z == 0,
          "mesh: bounds recalculated from the vertices");
    std::vector<uint8_t> out;
    check(a->get_channel(0, AttribFormat::Float32, 3, out) && out.size() == 48 && std::memcmp(out.data(), pos, 48) == 0,
          "mesh: vertices read back as set");
    std::vector<uint32_t> idx;
    check(a->get_indices(0, false, idx) && idx == std::vector<uint32_t>(tri, tri + 6) &&
              a->indices(0)->format == AttribFormat::UInt16,
          "mesh: triangles read back as set, stored as 16-bit");
    check(a->get_channel(1, AttribFormat::Float32, 3, out) && out.empty(), "mesh: an absent channel reads as empty");

    auto* b = new Mesh();
    b->set_channel(0, AttribFormat::Float32, 3, bytes(pos), 4, true);
    b->set_channel(4, AttribFormat::Float32, 2, bytes(uv), 4);
    b->set_indices(-1, 0, tri, 6, true, 0);
    check(a->channel(0) == b->channel(0) && a->channel(4) == b->channel(4) && a->indices(0) == b->indices(0) &&
              render::mesh_blob_stats().blobs == blobs_before + 3,
          "mesh: identical channels and indices are shared (3 blobs for 2 meshes)");
    const float pos2[12] = {2, 2, 0, 2, -2, 0, -2, 2, 0, -2, -2, 0};
    b->set_channel(0, AttribFormat::Float32, 3, bytes(pos2), 4, true);
    check(a->get_channel(0, AttribFormat::Float32, 3, out) && std::memcmp(out.data(), pos, 48) == 0 && b->extents.x == 2 &&
              a->extents.x == 1,
          "mesh: changing one mesh's vertices leaves the other's alone");

    a->recalculate_normals();
    bool unit = a->get_channel(1, AttribFormat::Float32, 3, out) && out.size() == 48;
    for (float f : floats(out)) unit = unit && std::isfinite(f);
    std::vector<float> n = floats(out);
    check(unit && std::fabs(n[2]) == 1 && n[0] == 0 && n[1] == 0, "mesh: RecalculateNormals gives unit normals along z");

    // Conversions on read.
    const uint8_t rgba[16] = {255, 0, 51, 255, 0, 255, 0, 128, 0, 0, 255, 0, 255, 255, 255, 255};
    a->set_channel(3, AttribFormat::UNorm8, 4, rgba, 4);
    check(a->get_channel(3, AttribFormat::Float32, 4, out) && floats(out)[0] == 1.0f && floats(out)[2] == 0.2f &&
              floats(out)[7] == 128.0f / 255.0f,
          "mesh: 8-bit colours read as floats (colors from colors32)");
    check(a->get_channel(0, AttribFormat::Float16, 3, out) && out.size() == 24 && out[0] == 0x00 && out[1] == 0x3c,
          "mesh: float vertices read as half floats");
    check(a->get_channel(4, AttribFormat::Float32, 3, out) && out.size() == 48 && floats(out)[2] == 0 && floats(out)[3] == 1,
          "mesh: 2D uv read as 3D, z zero");

    // A new vertex count pads (or cuts) the other channels.
    const float pos6[18] = {1, 1, 0, 1, -1, 0, -1, 1, 0, -1, -1, 0, 3, 3, 0, 4, 4, 0};
    a->set_channel(0, AttribFormat::Float32, 3, bytes(pos6), 6, true);
    check(a->vertex_count() == 6 && a->get_channel(4, AttribFormat::Float32, 2, out) && out.size() == 48 &&
              std::memcmp(out.data(), uv, 32) == 0 && floats(out)[8] == 0 && floats(out)[11] == 0,
          "mesh: more vertices pad uv with zeros");
    check(a->extents.x == 1 && a->center.x == 0, "mesh: bounds cover the vertices the triangles use");

    // Submesh bounds stay when the vertices change without a bounds recalculation.
    Vector3 c0, e0, c1, e1;
    a->submesh_bounds(0, c0, e0);
    const float pos6b[18] = {5, 5, 0, 5, -5, 0, -5, 5, 0, -5, -5, 0, 3, 3, 0, 4, 4, 0};
    a->set_channel(0, AttribFormat::Float32, 3, bytes(pos6b), 6, false);
    a->submesh_bounds(0, c1, e1);
    check(e1.x == e0.x && a->extents.x == 1, "mesh: DontRecalculateBounds keeps the mesh's and the submesh's bounds");
    a->recalculate_bounds();
    a->submesh_bounds(0, c1, e1);
    check(e1.x == 5 && a->extents.x == 5, "mesh: RecalculateBounds updates both");

    // Submeshes, topologies, index formats.
    const uint32_t quad[4] = {0, 1, 3, 2};
    a->set_indices(2, 2, quad, 4, false, 0);
    check(a->submesh_count() == 3 && a->indices(1) == nullptr && a->topology(2) == 2 && a->get_indices(2, false, idx) &&
              idx.size() == 4,
          "mesh: SetIndices on submesh 2 makes 3 submeshes; quads read back as quads");
    const uint32_t bad[3] = {0, 1, 9};
    a->set_indices(0, 0, bad, 3, false, 0);
    check(a->get_indices(0, false, idx) && idx.size() == 6, "mesh: an index past the vertices is refused, the old ones stay");
    gfx::DrawCall dc;
    gfx::VertexAttrib attribs[Mesh::kChannels];
    if (gfx::existing_device() || gfx::device()) {
        check(a->geometry(2, dc, attribs) && dc.index_count == 6 && dc.attrib_count == 4 && dc.stream_count == 4,
              "mesh: a quad submesh draws as 6 indices, one stream per channel");
        check(!a->geometry(1, dc, attribs), "mesh: an empty submesh draws nothing");
    }
    std::vector<float> big(70000 * 3, 0.0f);
    big[69999 * 3] = 7;
    auto* c = new Mesh();
    c->set_channel(0, AttribFormat::Float32, 3, bytes(big.data()), 70000, true);
    const uint32_t far_idx[3] = {0, 1, 69999};
    c->set_indices(-1, 0, far_idx, 3, true, 0);
    check(c->indices(0)->format == AttribFormat::UInt32 && c->extents.x == 3.5f,
          "mesh: indices past 65535 are stored as 32-bit");

    // Clear.
    b->clear(true);
    check(b->vertex_count() == 0 && b->has_channel(0) && b->channel(0)->dim == 3 && b->has_channel(4) &&
              b->submesh_count() == 1 && !b->indices(0) && b->extents.x == 0,
          "mesh: Clear(true) keeps the vertex layout, no vertices, one empty submesh");
    b->set_channel(0, AttribFormat::Float32, 3, bytes(pos), 4, true);
    check(b->get_channel(4, AttribFormat::Float32, 2, out) && out.size() == 32 && floats(out)[0] == 0,
          "mesh: after Clear(true), new vertices bring zeroed uv");
    b->clear(false);
    check(!b->has_channel(0) && !b->has_channel(4), "mesh: Clear(false) drops the layout too");

    // UploadMeshData(true) when the device copies can't be made: nothing is lost.
    render::geometry::fail_next_allocs(1);
    a->upload_mesh_data(true);
    check(a->readable && a->get_channel(0, AttribFormat::Float32, 3, out) && out.size() == 72 && a->get_indices(0, false, idx) &&
              idx.size() == 6,
          "mesh: UploadMeshData(true) with a failed device write keeps the mesh readable and its data");
    render::geometry::fail_next_allocs(0);

    // UploadMeshData(true).
    a->upload_mesh_data(true);
    check(!a->readable && !a->get_channel(0, AttribFormat::Float32, 3, out) && !a->get_indices(0, false, idx),
          "mesh: UploadMeshData(true): not readable, data can't be read");
    if (gfx::existing_device()) check(a->geometry(0, dc, attribs) && dc.index_count == 6, "mesh: ...and it still draws");
    check(a->vertex_count() == 6 && a->submesh_count() == 3, "mesh: ...and keeps its vertex and submesh counts");

    delete a;
    delete b;
    delete c;
    check(render::mesh_blob_stats().blobs == blobs_before, "mesh: destroyed meshes give their blobs back");

    // The geometry pool: spans and dedicated buffers come back only after the GPU's fence.
    gfx::Device* dev = gfx::existing_device() ? gfx::existing_device() : gfx::device();
    if (!dev) return;
    using render::geometry::Span;
    std::vector<uint8_t> large(300 * 1024, 7), small(64, 3);
    auto vstats = [] { return render::geometry::stats(gfx::BufferKind::Vertex); };
    size_t pages0 = vstats().pages;
    Span sb, ss;
    check(render::geometry::alloc(gfx::BufferKind::Vertex, large.data(), large.size(), sb) &&
              render::geometry::alloc(gfx::BufferKind::Vertex, small.data(), small.size(), ss) && vstats().pages >= pages0 + 1,
          "pool: a 300 KiB span gets a buffer of its own");
    size_t with_big = vstats().pages;
    render::geometry::release(gfx::BufferKind::Vertex, sb, large.size());
    render::geometry::release(gfx::BufferKind::Vertex, ss, small.size());
    check(vstats().pages == with_big, "pool: a released span keeps its buffer until the GPU passes the frame's fence");
    // Fences complete in order; wait (bounded) for the GPU.
    bool done = false;
    for (int i = 0; i < 2000 && !done; i++) {
        render::geometry::end_frame(0);
        done = vstats().pages == with_big - 1;
        if (!done) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(done, "pool: once the fence is done, the dedicated buffer is released");
    Span again;
    check(render::geometry::alloc(gfx::BufferKind::Vertex, large.data(), large.size(), again) && vstats().pages == with_big,
          "pool: a new large span reuses the released slot");
    render::geometry::release(gfx::BufferKind::Vertex, again, large.size());
    uint64_t f1 = dev->insert_fence(), f2 = dev->insert_fence();
    bool f2done = false;
    for (int i = 0; i < 2000 && !f2done; i++) {
        f2done = dev->fence_done(f2);
        if (!f2done) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(f1 < f2 && f2done && dev->fence_done(f1), "device: fences complete, in order");
    render::geometry::fail_next_allocs(1);
    Span failed;
    size_t spans = vstats().spans;
    check(!render::geometry::alloc(gfx::BufferKind::Vertex, small.data(), small.size(), failed) && vstats().spans == spans,
          "pool: a failed write allocates nothing");
    render::geometry::fail_next_allocs(0);

    // update_buffer failure cases and draw_immediate skipping draws when update_buffer returns false.
    {
        auto buf = dev->create_buffer(gfx::BufferKind::Vertex, 64, nullptr, gfx::BufferUsage::Dynamic);
        check(buf != nullptr && buf->size >= 64, "buffer: created 64-byte dynamic vertex buffer");
        if (buf) {
            std::vector<uint8_t> fit(buf->size, 0x5au);
            std::vector<uint8_t> oversized(buf->size + 1, 0xa5u);
            const uint64_t writes0 = gfx::counters().buffer_writes;
            check(!dev->update_buffer(buf.get(), oversized.data(), oversized.size()),
                  "buffer: update_buffer rejects oversized data");
            check(!dev->update_buffer(buf.get(), nullptr, 16) && !dev->update_buffer(buf.get(), fit.data(), 0) &&
                      !dev->update_buffer(nullptr, fit.data(), 16),
                  "buffer: update_buffer rejects null data, zero size, and null buffer");
            check(gfx::counters().buffer_writes == writes0, "buffer: rejected updates record no writes");
            gfx::inject_buffer_update_failures(1);
            check(!dev->update_buffer(buf.get(), fit.data(), 16) && gfx::counters().buffer_writes == writes0,
                  "buffer: update_buffer returns false on failed map/allocation without recording a write");
            gfx::inject_buffer_update_failures(0);
            check(dev->update_buffer(buf.get(), fit.data(), 16) && gfx::counters().buffer_writes == writes0 + 1,
                  "buffer: valid update_buffer succeeds after failures");
            const int64_t live0 = gfx::counters().buffers_live[int(gfx::BufferKind::Vertex)];
            const int64_t bytes0 = gfx::counters().buffer_bytes_live[int(gfx::BufferKind::Vertex)];
            gfx::inject_buffer_update_failures(1);
            auto failed_buf = dev->create_buffer(gfx::BufferKind::Vertex, 64, fit.data(), gfx::BufferUsage::Dynamic);
            gfx::inject_buffer_update_failures(0);
            check(!failed_buf && gfx::counters().buffers_live[int(gfx::BufferKind::Vertex)] == live0 &&
                      gfx::counters().buffer_bytes_live[int(gfx::BufferKind::Vertex)] == bytes0,
                  "buffer: create_buffer with failed initial dynamic upload returns null and restores live counters");
        }
        // draw_immediate (reached via render::blit) skips submitting a draw when update_buffer fails.
        auto rt = std::make_unique<render::RenderTexture>();
        rt->width = 4;
        rt->height = 4;
        auto src = std::make_unique<render::Texture2D>();
        src->reinitialize(4, 4, false, 0xff0000ffu);  // opaque red
        if (rt->create() && src->gpu() && render::find_shader("Hidden/BlitCopy")) {
            render::set_active_target(rt.get());
            render::gl_clear(false, true, Color{0, 0, 1, 1}, 1.0f);  // opaque blue
            const uint64_t draws0 = gfx::counters().draws;
            render::blit(src.get(), rt.get(), nullptr, -1);
            std::vector<uint8_t> px;
            const bool drew_red = render::read_back(rt.get(), 0, 0, 4, 4, px) && px.size() == 64 &&
                                  px[0] == 255 && px[1] == 0 && px[2] == 0 && px[3] == 255;
            check(gfx::counters().draws == draws0 + 1 && drew_red,
                  "draw_immediate: baseline blit submits draw and writes red pixels");

            render::set_active_target(rt.get());
            render::gl_clear(false, true, Color{0, 0, 1, 1}, 1.0f);  // back to blue
            const uint64_t draws1 = gfx::counters().draws;
            gfx::inject_buffer_update_failures(1);
            render::blit(src.get(), rt.get(), nullptr, -1);
            gfx::inject_buffer_update_failures(0);
            render::set_active_target(nullptr);
            px.clear();
            const bool stayed_blue = render::read_back(rt.get(), 0, 0, 4, 4, px) && px.size() == 64 &&
                                     px[0] == 0 && px[1] == 0 && px[2] == 255 && px[3] == 255;
            check(gfx::counters().draws == draws1 && stayed_blue,
                  "draw_immediate: skips draw when update_buffer returns false (0 draws, target untouched)");
        } else {
            check(false, "draw_immediate: render target, source texture, and Hidden/BlitCopy ready");
        }
    }

    // Camera.Render into the camera's target, Texture2D.ReadPixels from RenderTexture.active into part of a texture,
    // and that texture's pixel data (GetPixelData) through GetWritableImageData, by their icalls: a camera clearing a
    // 4x4 target to green, read into a red 3x3 texture.
    {
        using RenderFn = void (*)(intptr_t);
        using ReadFn = void (*)(intptr_t, const Rect*, int32_t, int32_t, bool);
        using DataFn = intptr_t (*)(intptr_t, int32_t);
        auto* render_cam = reinterpret_cast<RenderFn>(icalls::registered_for_test("UnityEngine.Camera::Render_Injected(System.IntPtr)"));
        auto* read_pixels = reinterpret_cast<ReadFn>(icalls::registered_for_test(
            "UnityEngine.Texture2D::ReadPixelsImpl_Injected(System.IntPtr,UnityEngine.Rect&,System.Int32,System.Int32,System.Boolean)"));
        auto* writable = reinterpret_cast<DataFn>(
            icalls::registered_for_test("UnityEngine.Texture2D::GetWritableImageData_Injected(System.IntPtr,System.Int32)"));
        auto rt = std::make_unique<render::RenderTexture>();
        rt->width = rt->height = 4;
        auto cam = std::make_unique<Camera>();
        cam->orthographic = true;
        cam->orthographic_size = 2;
        cam->target_texture = rt.get();
        cam->clear_flags = 2;
        cam->background = Color{0, 1, 0, 1};
        auto tex = std::make_unique<render::Texture2D>();
        tex->reinitialize(3, 3, false, 0xff0000ffu);  // opaque red
        tex->texture_format = render::fmt::tex::RGBA32;
        auto px = [&](int x, int y) {
            const uint8_t* p = &tex->pixels[(size_t(y) * 3 + size_t(x)) * 4];
            return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
        };
        const uint32_t red = 0xff0000ffu, green = 0xff00ff00u;
        if (render_cam && read_pixels && writable && rt->create()) {
            // From a script mid-frame (OnPostRender): the active target, its viewport (the whole 8x8 target, not the
            // camera's 4x4) and the GL matrices come back.
            auto other = std::make_unique<render::RenderTexture>();
            other->width = other->height = 8;
            render::RenderTexture* was_active = render::active_target();
            render::Matrix4 v0, p0, w0;
            render::get_render_matrices(v0, p0, w0);
            const render::Matrix4 view = render::Matrix4::trs({1, 2, 3}, Quaternion{0, 0, 0, 1}, {1, 1, 1});
            const render::Matrix4 proj = render::Matrix4::ortho(0, 8, 0, 8, -1, 100);
            render::set_active_target(other.get());
            render::set_render_matrices(view, proj, render::Matrix4::identity());
            render_cam(reinterpret_cast<intptr_t>(cam.get()));
            render::Matrix4 v1, p1, w1;
            render::get_render_matrices(v1, p1, w1);
            const Rect vp = render::pixel_viewport();
            check(render::active_target() == other.get() && vp.x == 0 && vp.y == 0 && vp.width == 8 && vp.height == 8 &&
                      std::memcmp(v1.m, view.m, sizeof view.m) == 0 && std::memcmp(p1.m, proj.m, sizeof proj.m) == 0,
                  "Camera.Render: the active target, viewport and GL matrices are as they were");
            render::set_render_matrices(v0, p0, w0);
            render::set_active_target(was_active);
            render::RenderTexture* was = render::active_target();
            render::set_active_target(rt.get());
            const Rect inside{1, 1, 2, 2};
            read_pixels(reinterpret_cast<intptr_t>(tex.get()), &inside, 1, 0, false);
            check(px(1, 0) == green && px(2, 0) == green && px(1, 1) == green && px(2, 1) == green && px(0, 0) == red &&
                      px(0, 1) == red && px(1, 2) == red && tex->dirty,
                  "Camera.Render then ReadPixels: the target's green, at (1, 0) of the texture only");
            const Rect past{3, 3, 2, 2};  // one pixel of it inside the 4x4 target
            read_pixels(reinterpret_cast<intptr_t>(tex.get()), &past, 0, 2, false);
            check(px(0, 2) == green && px(1, 2) == red, "ReadPixels: a rectangle past the target reads the part inside");
            render::set_active_target(was);
            auto* data = reinterpret_cast<uint8_t*>(writable(reinterpret_cast<intptr_t>(tex.get()), 0));
            check(data == tex->pixels.data(), "GetWritableImageData: an RGBA32 texture's pixels");
            if (data) {
                tex->dirty = false;
                writable(reinterpret_cast<intptr_t>(tex.get()), 0);
                data[(2 * 3 + 2) * 4 + 1] = 0xff;  // pixel (2, 2): red to yellow, as GetPixelData<Color32> writes
                check(tex->dirty && px(2, 2) == 0xff00ffffu, "GetWritableImageData: written through, uploaded on Apply");
            }
            tex->texture_format = render::fmt::tex::ARGB32;
            check(!writable(reinterpret_cast<intptr_t>(tex.get()), 0),
                  "GetWritableImageData: no data for a format its CPU copy isn't laid out as (ARGB32)");
        } else {
            check(false, "Camera.Render / ReadPixels / GetWritableImageData: icalls registered, render target ready");
        }
        cam->target_texture = nullptr;
    }

    // SpriteShapeRenderer: geometry written through the SpriteShapeModule's icalls (SetMeshDataCount, GetDataInfo,
    // SetSegmentCount: what GetChannels / GetSegments wrap as NativeArrays), drawn by a camera: a quad over its
    // whole view (the fill) and its left half (an edge segment, material 0, no sprite), in the renderer's colour.
    {
        using SizeFn = void (*)(intptr_t, int32_t, int32_t);
        using CountFn = void (*)(intptr_t, int32_t);
        using InfoFn = void (*)(intptr_t, int32_t, void*);
        using ColorFn = void (*)(intptr_t, const Color*);
        using RenderFn = void (*)(intptr_t);
        struct Info {
            void* buffer;
            int32_t count, offset, stride;
        };
        auto* set_size = reinterpret_cast<SizeFn>(icalls::registered_for_test(
            "UnityEngine.U2D.SpriteShapeRenderer::SetMeshDataCount_Injected(System.IntPtr,System.Int32,System.Int32)"));
        auto* set_segments = reinterpret_cast<CountFn>(
            icalls::registered_for_test("UnityEngine.U2D.SpriteShapeRenderer::SetSegmentCount_Injected(System.IntPtr,System.Int32)"));
        auto* data_info = reinterpret_cast<InfoFn>(icalls::registered_for_test(
            "UnityEngine.U2D.SpriteShapeRenderer::GetDataInfo_Injected(System.IntPtr,UnityEngine.U2D.SpriteShapeDataType,UnityEngine.U2D.SpriteChannelInfo&)"));
        auto* set_color = reinterpret_cast<ColorFn>(
            icalls::registered_for_test("UnityEngine.U2D.SpriteShapeRenderer::set_color_Injected(System.IntPtr,UnityEngine.Color&)"));
        auto* render_cam = reinterpret_cast<RenderFn>(icalls::registered_for_test("UnityEngine.Camera::Render_Injected(System.IntPtr)"));
        auto* go = new GameObject();
        go->name = "probe sprite shape";
        auto* t = new Transform();
        go->add_component(t);
        auto* ss = new render::SpriteShapeRenderer();
        go->add_component(ss);
        auto rt = std::make_unique<render::RenderTexture>();
        rt->width = rt->height = 4;
        auto cam = std::make_unique<Camera>();
        cam->orthographic = true;
        cam->orthographic_size = 2;
        cam->target_texture = rt.get();
        cam->clear_flags = 2;
        cam->background = Color{0, 0, 0, 1};
        if (set_size && set_segments && data_info && set_color && render_cam && rt->create()) {
            const auto self = reinterpret_cast<intptr_t>(ss);
            const Color red{1, 0, 0, 1};
            set_color(self, &red);
            set_size(self, 8, 12);
            Info idx{}, pos{}, uv{}, seg{};
            data_info(self, 0, &idx);
            data_info(self, 3, &pos);
            data_info(self, 4, &uv);
            set_segments(self, 2);
            data_info(self, 1, &seg);
            check(idx.count == 12 && idx.stride == 2 && pos.count == 8 && pos.stride == 12 && uv.count == 8 && uv.stride == 8 &&
                      seg.count == 2 && seg.stride == 16 && idx.buffer && pos.buffer && uv.buffer && seg.buffer,
                  "SpriteShapeRenderer: GetDataInfo describes the buffers SetMeshDataCount / SetSegmentCount sized");
            auto* P = static_cast<Vector3*>(pos.buffer);
            auto* U = static_cast<Vector2*>(uv.buffer);
            auto* I = static_cast<uint16_t*>(idx.buffer);
            auto* G = static_cast<int32_t*>(seg.buffer);
            // x0 y0 x1 y1 (the view is 4x4 units): the fill on the right half, the edge on the left. Each segment's
            // indices count from its own first vertex, as Unity's: the edge's 0..3 are vertices 4..7.
            const float quads[2][4] = {{0, -2, 2, 2}, {-2, -2, 0, 2}};
            for (int q = 0; q < 2; q++) {
                const float* r = quads[q];
                P[4 * q + 0] = {r[0], r[1], 10};
                P[4 * q + 1] = {r[0], r[3], 10};
                P[4 * q + 2] = {r[2], r[3], 10};
                P[4 * q + 3] = {r[2], r[1], 10};
                for (int k = 0; k < 4; k++) U[4 * q + k] = {0.5f, 0.5f};
                const uint16_t tri[6] = {0, 1, 2, 0, 2, 3};
                for (int k = 0; k < 6; k++) I[6 * q + k] = tri[k];
                G[4 * q + 0] = q;   // geomIndex: 0 the fill, then an edge
                G[4 * q + 1] = 6;   // indexCount
                G[4 * q + 2] = 4;   // vertexCount
                G[4 * q + 3] = -1;  // spriteIndex
            }
            const Color half{0, 1, 0, 1};  // then green, the fill alone
            render_cam(reinterpret_cast<intptr_t>(cam.get()));
            std::vector<uint8_t> px;
            const bool read = render::read_back(rt.get(), 0, 0, 4, 4, px) && px.size() == 64;
            bool all_red = read;
            for (size_t i = 0; read && i < 64; i += 4) all_red = all_red && px[i] == 255 && px[i + 1] == 0 && px[i + 2] == 0;
            check(all_red, "SpriteShapeRenderer: the fill and the edge segment (indices from its own first vertex) cover the "
                           "view, in its colour");
            set_color(self, &half);
            set_segments(self, 1);  // only the fill now: the right half
            render_cam(reinterpret_cast<intptr_t>(cam.get()));
            auto pixel = [&](int x, int y, int c) { return px[size_t(y * 4 + x) * 4 + size_t(c)]; };
            const bool green = render::read_back(rt.get(), 0, 0, 4, 4, px) && px.size() == 64 && pixel(3, 0, 1) == 255 &&
                               pixel(3, 3, 1) == 255 && pixel(0, 0, 1) == 0 && pixel(0, 0, 0) == 0;
            check(green, "SpriteShapeRenderer: a new colour and segment count show on the next draw");
            I[0] = 7;  // past the fill's 4 vertices
            render_cam(reinterpret_cast<intptr_t>(cam.get()));
            const bool skipped = render::read_back(rt.get(), 0, 0, 4, 4, px) && px.size() == 64 && pixel(3, 0, 1) == 0;
            check(skipped, "SpriteShapeRenderer: a segment with an index past its vertices isn't drawn");
            I[0] = 0;
            Info bb{};
            data_info(self, 2, &bb);
            check(bb.buffer && bb.count == 1 && bb.stride == 24, "SpriteShapeRenderer: GetBounds() is one Bounds");
            go->set_active_self(false);
            const Color blue{0, 0, 1, 1};
            set_color(self, &blue);
            render_cam(reinterpret_cast<intptr_t>(cam.get()));
            const bool cleared = render::read_back(rt.get(), 0, 0, 4, 4, px) && px.size() == 64 && px[0] == 0 && px[1] == 0 &&
                                 px[2] == 0;
            check(cleared, "SpriteShapeRenderer: an inactive GameObject's shape isn't drawn");
        } else {
            check(false, "SpriteShapeRenderer: icalls registered, render target ready");
        }
        cam->target_texture = nullptr;
        player::destroy_immediate(go);
    }
}

namespace dxbc_test {

// A shader model 4.0 vertex program assembled from tokens, in a DXBC container with only an SHDR
// chunk: enough for render::canonical_object_transform, which reads nothing else.
struct Asm {
    std::vector<uint32_t> code;
    static uint32_t swz(int x, int y, int z, int w) { return uint32_t(x | y << 2 | z << 4 | w << 6); }
    // Operands: type 0 temp, 1 input, 2 output, 8 constant buffer.
    static std::vector<uint32_t> dst(uint32_t type, uint32_t reg, uint32_t mask = 0xf) {
        return {2u | (0u << 2) | (mask << 4) | (type << 12) | (1u << 20), reg};
    }
    static std::vector<uint32_t> src(uint32_t type, uint32_t reg, uint32_t s = 0xE4) {
        return {2u | (1u << 2) | (s << 4) | (type << 12) | (1u << 20), reg};
    }
    static std::vector<uint32_t> cb(uint32_t slot, uint32_t reg) {
        return {2u | (1u << 2) | (0xE4u << 4) | (8u << 12) | (2u << 20), slot, reg};
    }
    void op(uint32_t opcode, std::initializer_list<std::vector<uint32_t>> operands) {
        std::vector<uint32_t> body;
        for (auto& o : operands) body.insert(body.end(), o.begin(), o.end());
        code.push_back(opcode | (uint32_t(body.size() + 1) << 24));
        code.insert(code.end(), body.begin(), body.end());
    }
    std::vector<uint8_t> dxbc() const {
        std::vector<uint32_t> shdr = {(1u << 16) | (4u << 4), uint32_t(code.size() + 3)};
        shdr.insert(shdr.end(), code.begin(), code.end());
        shdr.push_back(62u | (1u << 24));  // ret
        uint32_t chunk = uint32_t(shdr.size() * 4), total = 36 + 8 + chunk;
        std::vector<uint8_t> out(total, 0);
        std::memcpy(out.data(), "DXBC", 4);
        uint32_t hdr[4] = {1, total, 1, 36};
        std::memcpy(&out[20], hdr, 16);
        std::memcpy(&out[36], "SHDR", 4);
        std::memcpy(&out[40], &chunk, 4);
        std::memcpy(&out[44], shdr.data(), chunk);
        return out;
    }
};

enum : uint32_t { kAdd = 0, kMad = 50, kMov = 54, kMul = 56 };

// mul(cb0[0..3], float4(v0.xyz, 1)) in FXC's order (y, x, z), into r0, then optional extras.
void transform(Asm& a, int interrupt_after = -1, const std::function<void(Asm&)>& extra = nullptr, uint32_t last_dst = 0) {
    const uint32_t rep_y = Asm::swz(1, 1, 1, 1), rep_x = Asm::swz(0, 0, 0, 0), rep_z = Asm::swz(2, 2, 2, 2);
    a.op(kMul, {Asm::dst(0, 0), Asm::src(1, 0, rep_y), Asm::cb(0, 1)});
    if (interrupt_after == 0) extra(a);
    a.op(kMad, {Asm::dst(0, 0), Asm::cb(0, 0), Asm::src(1, 0, rep_x), Asm::src(0, 0)});
    if (interrupt_after == 1) extra(a);
    a.op(kMad, {Asm::dst(0, 0), Asm::cb(0, 2), Asm::src(1, 0, rep_z), Asm::src(0, 0)});
    if (interrupt_after == 2) extra(a);
    a.op(kAdd, {Asm::dst(0, last_dst), Asm::src(0, 0), Asm::cb(0, 3)});
}

bool scan(const Asm& a) {
    std::vector<uint8_t> d = a.dxbc();
    return render::canonical_object_transform(d.data(), d.size(), 0, 0, 0);
}

}  // namespace dxbc_test

#ifdef _WIN32
// HLSL compiled by the system's d3dcompiler_47.dll (FXC), to get real input signatures.
std::vector<uint8_t> compile_hlsl(const char* src, const char* target, std::string& error) {
    using Compile = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT,
                                     UINT, ID3DBlob**, ID3DBlob**);
    static HMODULE dll = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = dll ? reinterpret_cast<Compile>(reinterpret_cast<void*>(GetProcAddress(dll, "D3DCompile"))) : nullptr;
    if (!compile) {
        error = "d3dcompiler_47.dll not available";
        return {};
    }
    ID3DBlob *code = nullptr, *errors = nullptr;
    HRESULT hr = compile(src, std::strlen(src), "probe", nullptr, nullptr, "main", target, 0, 0, &code, &errors);
    if (errors) {
        error.assign(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize());
        errors->Release();
    }
    std::vector<uint8_t> out;
    if (SUCCEEDED(hr) && code) {
        const uint8_t* p = static_cast<const uint8_t*>(code->GetBufferPointer());
        out.assign(p, p + code->GetBufferSize());
    }
    if (code) code->Release();
    return out;
}
#endif

// When the batcher may merge draws: the DXBC check on synthetic and compiled programs, and the
// system values that forbid batching.
void probe_batching() {
    using namespace dxbc_test;
    {
        Asm a;
        transform(a);
        a.op(kMul, {Asm::dst(0, 1), Asm::src(0, 0, Asm::swz(1, 1, 1, 1)), Asm::cb(0, 5)});
        a.op(kMov, {Asm::dst(2, 0), Asm::src(0, 1)});
        check(scan(a), "dxbc: the canonical shape (mul, mad, mad, add into r0, then the view-projection) accepted");
    }
    {
        Asm a;
        transform(a, 0, [](Asm& x) { x.op(kMov, {Asm::dst(2, 1), Asm::src(0, 0)}); });
        check(!scan(a), "dxbc: the partial sum copied to an output after the first mul: refused");
    }
    {
        Asm a;
        transform(a, 1, [](Asm& x) { x.op(kMov, {Asm::dst(0, 2), Asm::src(0, 0)}); });
        check(!scan(a), "dxbc: the partial sum copied to another register between the mads: refused");
    }
    {
        Asm a;
        transform(a, -1, nullptr, 1);  // add r1, r0, cb0[3]: r0 keeps the sum without translation
        a.op(kMov, {Asm::dst(2, 1), Asm::src(0, 0)});
        check(!scan(a), "dxbc: the translation added into another register, leaving the partial sum: refused");
    }
    {
        Asm a;
        transform(a, 2, [](Asm& x) { x.op(kMov, {Asm::dst(0, 3), Asm::src(0, 4)}); });
        check(!scan(a), "dxbc: an unrelated instruction inside the sequence: refused (straight line only)");
    }
    {
        Asm a;
        transform(a);
        a.op(kMov, {Asm::dst(2, 1), Asm::src(1, 0)});
        check(!scan(a), "dxbc: the position read again elsewhere: refused");
    }
    {
        Asm a;
        transform(a);
        a.op(kMov, {Asm::dst(2, 1), Asm::cb(0, 3)});
        check(!scan(a), "dxbc: the matrix's translation read elsewhere: refused");
    }
#ifdef _WIN32
    gfx::Device* dev = gfx::existing_device() ? gfx::existing_device() : gfx::device();
    if (!dev) return;
    const char* common =
        "cbuffer PerFrame : register(b0) { float4x4 unity_MatrixVP; };\n"
        "cbuffer PerDraw : register(b1) { float4x4 unity_ObjectToWorld; };\n";
    const char* plain_vs = "float4 main(float3 p : POSITION) : SV_Position { return mul(unity_MatrixVP, mul(unity_ObjectToWorld, float4(p, 1))); }";
    const char* vid_vs = "float4 main(float3 p : POSITION, uint id : SV_VertexID) : SV_Position { return mul(unity_MatrixVP, mul(unity_ObjectToWorld, float4(p, 1))) + float(id & 1) * 0.001; }";
    const char* iid_vs = "float4 main(float3 p : POSITION, uint id : SV_InstanceID) : SV_Position { return mul(unity_MatrixVP, mul(unity_ObjectToWorld, float4(p, 1))) + float(id) * 0.001; }";
    const char* leak_vs =
        "struct O { float4 pos : SV_Position; float3 obj : TEXCOORD0; };\n"
        "O main(float3 p : POSITION) { O o; float4 w = mul(unity_ObjectToWorld, float4(p, 1)); o.pos = mul(unity_MatrixVP, w);"
        " o.obj = w.xyz - unity_ObjectToWorld._m03_m13_m23; return o; }";
    const char* plain_ps = "float4 main() : SV_Target { return float4(1, 1, 1, 1); }";
    const char* pid_ps = "float4 main(uint id : SV_PrimitiveID) : SV_Target { return float4(id & 1, 1, 1, 1); }";
    auto program = [&](const char* body, gfx::Stage stage, std::vector<uint8_t>* keep = nullptr) -> std::unique_ptr<gfx::Program> {
        std::string err, src = std::string(stage == gfx::Stage::Vertex ? common : "") + body;
        std::vector<uint8_t> blob = compile_hlsl(src.c_str(), stage == gfx::Stage::Vertex ? "vs_4_0" : "ps_4_0", err);
        if (blob.empty()) {
            info("compile failed: %s", err.c_str());
            return nullptr;
        }
        if (keep) *keep = blob;
        return dev->create_program(stage, blob.data(), blob.size());
    };
    std::vector<uint8_t> plain_blob, leak_blob;
    auto vs = program(plain_vs, gfx::Stage::Vertex, &plain_blob), vid = program(vid_vs, gfx::Stage::Vertex),
         iid = program(iid_vs, gfx::Stage::Vertex), leak = program(leak_vs, gfx::Stage::Vertex, &leak_blob);
    auto ps = program(plain_ps, gfx::Stage::Fragment), pid = program(pid_ps, gfx::Stage::Fragment);
    if (!vs || !vid || !iid || !leak || !ps || !pid) {
        check(false, "batching: the test programs compile (d3dcompiler_47)");
        return;
    }
    check(render::programs_allow_batching(vs.get(), ps.get()), "batching: plain programs may be batched");
    check(vid->system_values & gfx::kReadsVertexId, "batching: SV_VertexID is seen in the input signature");
    check(!render::programs_allow_batching(vid.get(), ps.get()), "batching: a vertex program reading SV_VertexID is never batched");
    check(!render::programs_allow_batching(iid.get(), ps.get()), "batching: a vertex program reading SV_InstanceID is never batched");
    check(pid->system_values & gfx::kReadsPrimitiveId, "batching: SV_PrimitiveID is seen in the fragment program's signature");
    check(!render::programs_allow_batching(vs.get(), pid.get()), "batching: a fragment program reading SV_PrimitiveID is never batched");
    int pos_reg = -1;
    for (const auto& in : vs->inputs)
        if (in.semantic == gfx::Semantic::Position) pos_reg = in.register_;
    check(render::canonical_object_transform(plain_blob.data(), plain_blob.size(), pos_reg, 1, 0),
          "dxbc: FXC's own mul(unity_ObjectToWorld, float4(p, 1)) accepted");
    check(!render::canonical_object_transform(leak_blob.data(), leak_blob.size(), pos_reg, 1, 0),
          "dxbc: FXC's output for a shader that also reads the matrix's translation: refused");
#endif
}

namespace png_test {

uint32_t crc32(const uint8_t* p, size_t n, uint32_t c = 0xffffffffu) {
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1)));
    }
    return c;
}

void put32(std::vector<uint8_t>& v, uint32_t x) {
    for (int s = 24; s >= 0; s -= 8) v.push_back(uint8_t(x >> s));
}

void chunk(std::vector<uint8_t>& png, const char* type, const std::vector<uint8_t>& data) {
    put32(png, uint32_t(data.size()));
    size_t start = png.size();
    png.insert(png.end(), type, type + 4);
    png.insert(png.end(), data.begin(), data.end());
    put32(png, crc32(&png[start], png.size() - start) ^ 0xffffffffu);
}

// zlib with stored blocks: any inflater must handle them, and the filters still vary.
std::vector<uint8_t> zlib_stored(const std::vector<uint8_t>& raw) {
    std::vector<uint8_t> z = {0x78, 0x01};
    size_t at = 0;
    do {
        size_t n = std::min<size_t>(65535, raw.size() - at);
        z.push_back(at + n == raw.size() ? 1 : 0);
        z.push_back(uint8_t(n));
        z.push_back(uint8_t(n >> 8));
        z.push_back(uint8_t(~n));
        z.push_back(uint8_t(~n >> 8));
        z.insert(z.end(), raw.begin() + ptrdiff_t(at), raw.begin() + ptrdiff_t(at + n));
        at += n;
    } while (at < raw.size());
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw) {
        a = (a + c) % 65521;
        b = (b + a) % 65521;
    }
    put32(z, b << 16 | a);
    return z;
}

int paeth(int a, int b, int c) {
    int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
    return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}

struct Kind {
    int color, depth;
    bool trns, interlace;
};

int channels(int color) { return color == 0 ? 1 : color == 2 ? 3 : color == 3 ? 1 : color == 4 ? 2 : 4; }

// A w x h image of the kind, every sample from a fixed sequence; with tRNS, about a quarter of
// the pixels are the transparent key (or palette entries with alpha 0 and a non-zero colour).
std::vector<uint8_t> make_png(const Kind& k, int w, int h) {
    const int ch = channels(k.color), maxv = (1 << k.depth) - 1;
    uint32_t seed = 12345u + uint32_t(k.color * 100 + k.depth * 10 + k.trns * 3 + k.interlace);
    auto rnd = [&] {
        seed = seed * 1664525u + 1013904223u;
        return seed >> 8;
    };
    const int key[3] = {maxv / 3, maxv / 2 + 1 > maxv ? maxv : maxv / 2 + 1, maxv};
    std::vector<int> samples(size_t(w) * h * ch);
    for (int i = 0; i < w * h; i++)
        for (int c = 0; c < ch; c++) {
            int v = int(rnd() % uint32_t(maxv + 1));
            if (k.trns && (k.color == 0 || k.color == 2) && i % 4 == 1) v = key[c];
            if ((k.color == 4 || k.color == 6) && c == ch - 1 && i % 5 == 2) v = 0;  // alpha 0, colour kept
            samples[size_t(i) * ch + c] = v;
        }
    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'}, ihdr;
    put32(ihdr, uint32_t(w));
    put32(ihdr, uint32_t(h));
    ihdr.insert(ihdr.end(), {uint8_t(k.depth), uint8_t(k.color), 0, 0, uint8_t(k.interlace ? 1 : 0)});
    chunk(png, "IHDR", ihdr);
    if (k.color == 3) {
        std::vector<uint8_t> plte, trns;
        for (int i = 0; i <= maxv; i++) {
            plte.insert(plte.end(), {uint8_t(rnd()), uint8_t(rnd()), uint8_t(rnd() | 1)});
            trns.push_back(i % 3 == 1 ? 0 : uint8_t(rnd()));
        }
        chunk(png, "PLTE", plte);
        if (k.trns) chunk(png, "tRNS", trns);
    } else if (k.trns && (k.color == 0 || k.color == 2)) {
        std::vector<uint8_t> t;
        for (int c = 0; c < ch; c++) t.insert(t.end(), {uint8_t(key[c] >> 8), uint8_t(key[c])});
        chunk(png, "tRNS", t);
    }
    // Rows of each pass (Adam7 or the whole image), packed, each with a filter in turn.
    static const int ax[7] = {0, 4, 0, 2, 0, 1, 0}, ay[7] = {0, 0, 4, 0, 2, 0, 1}, dx[7] = {8, 8, 4, 4, 2, 2, 1},
                     dy[7] = {8, 8, 8, 4, 4, 2, 2};
    const int bpp_bits = ch * k.depth, bpp = std::max(1, bpp_bits / 8);
    std::vector<uint8_t> raw;
    int filter = 0;
    for (int pass = 0; pass < (k.interlace ? 7 : 1); pass++) {
        int x0 = k.interlace ? ax[pass] : 0, y0 = k.interlace ? ay[pass] : 0, sx = k.interlace ? dx[pass] : 1,
            sy = k.interlace ? dy[pass] : 1;
        int pw = x0 >= w ? 0 : (w - x0 + sx - 1) / sx, ph = y0 >= h ? 0 : (h - y0 + sy - 1) / sy;
        if (!pw || !ph) continue;
        size_t row_bytes = (size_t(pw) * bpp_bits + 7) / 8;
        std::vector<uint8_t> prev(row_bytes, 0), cur(row_bytes);
        for (int py = 0; py < ph; py++) {
            std::fill(cur.begin(), cur.end(), 0);
            size_t bit = 0;
            for (int px = 0; px < pw; px++) {
                int i = (y0 + py * sy) * w + x0 + px * sx;
                for (int c = 0; c < ch; c++) {
                    int v = samples[size_t(i) * ch + c];
                    if (k.depth == 16) {
                        cur[bit / 8] = uint8_t(v >> 8);
                        cur[bit / 8 + 1] = uint8_t(v);
                    } else if (k.depth == 8) {
                        cur[bit / 8] = uint8_t(v);
                    } else {
                        cur[bit / 8] |= uint8_t(v << (8 - k.depth - int(bit % 8)));
                    }
                    bit += size_t(k.depth);
                }
            }
            raw.push_back(uint8_t(filter));
            for (size_t x = 0; x < row_bytes; x++) {
                int a = x >= size_t(bpp) ? cur[x - size_t(bpp)] : 0, b = prev[x], c = x >= size_t(bpp) ? prev[x - size_t(bpp)] : 0;
                int pred = filter == 0 ? 0 : filter == 1 ? a : filter == 2 ? b : filter == 3 ? (a + b) / 2 : paeth(a, b, c);
                raw.push_back(uint8_t(cur[x] - pred));
            }
            prev = cur;
            filter = (filter + 1) % 5;
        }
    }
    chunk(png, "IDAT", zlib_stored(raw));
    chunk(png, "IEND", {});
    return png;
}

}  // namespace png_test

// LoadImage's decoder against stb_image (what it returned before Wuffs), byte for byte, over
// every PNG kind: palette 1/2/4/8, gray 1/2/4/8/16, gray+alpha 8/16, RGB 8/16, RGBA 8/16,
// with and without tRNS where it applies, plain and Adam7, at a size that splits Adam7 passes.
void probe_png() {
    using png_test::Kind;
    std::vector<Kind> kinds;
    for (bool interlace : {false, true})
        for (int depth : {1, 2, 4, 8, 16}) {
            kinds.push_back({0, depth, false, interlace});
            kinds.push_back({0, depth, true, interlace});
            if (depth <= 8) {
                kinds.push_back({3, depth, false, interlace});
                kinds.push_back({3, depth, true, interlace});
            }
            if (depth >= 8) {
                kinds.push_back({2, depth, false, interlace});
                kinds.push_back({2, depth, true, interlace});
                kinds.push_back({4, depth, false, interlace});
                kinds.push_back({6, depth, false, interlace});
            }
        }
    int same = 0, differ = 0;
    for (const Kind& k : kinds) {
        std::vector<uint8_t> png = png_test::make_png(k, 13, 11), a, b;
        int wa = 0, ha = 0, wb = 0, hb = 0;
        bool oka = render::image::decode(png.data(), png.size(), a, wa, ha, true);
        bool okb = render::image::decode_reference(png.data(), png.size(), b, wb, hb, true);
        bool ok = oka && okb && wa == wb && ha == hb && a == b && wa == 13 && ha == 11;
        (ok ? same : differ)++;
        if (!ok)
            check(false, "png: colour type %d, %d-bit%s%s: LoadImage's decode differs from stb_image", k.color, k.depth,
                  k.trns ? ", tRNS" : "", k.interlace ? ", Adam7" : "");
    }
    check(differ == 0, "png: %d PNG kinds decode byte-identical to stb_image (%d differ)", same, differ);
}

// The TEST-ONLY call harness's guards (test_calls.h): its allowlist and its sandbox check.
void probe_testcalls() {
    using namespace test_calls;
    // The allowlist is opt-in: nothing is allowed until one is set, then exactly what it names.
    set_allowlist({});
    check(!allowlist_problem("Probe.Save.Data", "save", "").empty(), "allowlist: empty by default, every call refused");
    std::vector<Allowed> allowed;
    check(parse_allowlist("Probe.Save.Data.setRank(iiib); Probe.Save.Data.setFlag(bb),\n# comment\nProbe.Save.Data.save()",
                          allowed)
                  .empty() &&
              allowed.size() == 3,
          "allowlist: three entries parsed (';', ',' and newlines, a comment)");
    check(!parse_allowlist("Probe.Save.Data.save", allowed).empty(), "allowlist: an entry without its signature refused");
    check(!parse_allowlist("Data.save()", allowed).empty(), "allowlist: an entry without a namespace refused");
    check(!parse_allowlist("Probe.Save.Data.save(s)", allowed).empty(), "allowlist: an unknown parameter kind refused");
    check(!parse_allowlist("Probe.Save.Data.save(i", allowed).empty(), "allowlist: an unclosed signature refused");
    check(parse_allowlist("Probe.Save.Data.setRank(iiib); Probe.Save.Data.setFlag(bb); Probe.Save.Data.save()", allowed)
              .empty(),
          "allowlist: parsed again");
    set_allowlist(allowed);
    const std::string ss = "Probe.Save.Data";
    check(allowlist_problem(ss, "save", "").empty(), "allowlist: Data.save() allowed");
    check(allowlist_problem(ss, "setRank", "iiib").empty(), "allowlist: Data.setRank(int, int, int, bool) allowed");
    check(allowlist_problem(ss, "setFlag", "bb").empty(), "allowlist: Data.setFlag(bool, bool) allowed");
    check(!allowlist_problem(ss, "setRank", "iii").empty(), "allowlist: a different signature refused");
    check(!allowlist_problem(ss, "init", "").empty(), "allowlist: Data.init refused");
    check(!allowlist_problem("UnityEngine.Application", "Quit", "").empty(), "allowlist: Application.Quit refused");
    check(!allowlist_problem("System.IO.Directory", "Delete", "").empty(), "allowlist: System.IO.Directory.Delete refused");
    set_allowlist({});
    const std::string w = "C:/radical-probe/work", sb = w + "/sandbox", prefs = sb + "/PlayerPrefs/Co/Product.txt";
    check(sandbox_problem(w, sb, sb + "/Co/Product", prefs, sb + "/temp").empty(), "sandbox: paths inside <work>/sandbox accepted");
    check(!sandbox_problem(w, sb, "C:/Users/someone/AppData/LocalLow/Co/Product", prefs, sb + "/temp").empty(),
          "sandbox: persistentDataPath outside the sandbox refused");
    check(!sandbox_problem(w, sb, sb + "/../../elsewhere", prefs, sb + "/temp").empty(), "sandbox: a '..' escape refused");
    check(!sandbox_problem(w, sb, w + "/sandbox2/Co/Product", prefs, sb + "/temp").empty(),
          "sandbox: a sibling whose name starts with the sandbox's refused");
    check(!sandbox_problem(w, "C:/elsewhere/sandbox", "C:/elsewhere/sandbox/Co/Product", "C:/elsewhere/sandbox/p.txt",
                           "C:/elsewhere/sandbox/temp")
               .empty(),
          "sandbox: a sandbox outside --work refused");
    check(!sandbox_problem(w, sb, sb + "/Co/Product", prefs, "D:/temp").empty(), "sandbox: temporaryCachePath outside refused");
    // This run's own paths, as the host set them.
    check(path_inside(state.persistent_data_path, state.temporary_cache_path + "/..") &&
              path_inside(state.prefs_path, state.temporary_cache_path + "/.."),
          "sandbox: this run's persistentDataPath and PlayerPrefs share the temp cache's sandbox");
}

// The texture pack (render/texture_pack.h): every frame of every source drawn from the source and
// from its page, compared. Needs --texture-pack. RADICAL_TEXTURE_PACK_CHECK_SOURCES=n checks the
// first n sources only; RADICAL_TEXTURE_PACK_CHECK_SHADER names the shader (default Hidden/BlitCopy,
// which the manifest must declare). Every variant of every source must be identical, every draw
// must have gone to a page, and every source must have every variant.
void probe_texture_pack() {
    namespace tp = render::texture_pack;
    if (!tp::active()) {
        check(false, "texture-pack: needs --texture-pack <manifest>");
        return;
    }
    int limit = 0;
    if (const char* e = std::getenv("RADICAL_TEXTURE_PACK_CHECK_SOURCES")) limit = std::atoi(e);
    const char* shader = std::getenv("RADICAL_TEXTURE_PACK_CHECK_SHADER");
    std::vector<tp::CheckResult> results = tp::check_draws(limit, 4096, shader ? shader : "");
    const size_t sources = tp::manifest().sources.size();
    const size_t wanted = limit > 0 ? std::min<size_t>(size_t(limit), sources) : sources;
    std::vector<int> passed(wanted, 0);
    size_t variants = 0;
    for (const auto& r : results) {
        if (r.source == 0) variants += r.variant != "-";
        const bool ok = !r.failed && r.pixels_drawn > 0 && r.pixels_differing == 0 && r.redirected == r.draws && r.draws > 0;
        if (ok && r.source >= 0 && size_t(r.source) < wanted) passed[size_t(r.source)]++;
        check(ok, "texture-pack: source %d %-26s %5d frames (%d tiled), %d draws, %d to pages, %lld pixels drawn, %lld differ "
              "(max %d per channel)%s%s", r.source, r.variant.c_str(), r.frames, r.tiles, r.draws, r.redirected, r.pixels_drawn,
              r.pixels_differing, r.max_channel_difference, r.failed ? " -- " : "", r.why.c_str());
    }
    int complete = 0;
    for (size_t k = 0; k < wanted; k++) complete += variants > 0 && size_t(passed[k]) == variants;
    check(complete == int(wanted) && variants > 0, "texture-pack: %d of %zu sources passed all %zu variants", complete, wanted, variants);
    tp::log_run_end();
}

// The game's shader programs, by SHA-256 (render/shader.h): what a texture pack's pass declarations
// name (render/texture_pack_manifest.h). Writes programs.tsv in the run folder: shader, pass,
// keywords, vertex SHA-256, fragment SHA-256 (the DXBC), and the Cg digests of the programs GXM runs
// for them (render/program_source.h; empty with no Cg program), one line per pair of variants with
// the same keywords. Then where the Cg program comes from (built-in, game, or empty for none), and the
// names of the constants (both stages) and textures (the fragment stage) the game's programs bind, which
// a Cg program reads by name (docs/vita-shaders.md).
// RADICAL_PROGRAMS_SHADERS=<name>,<name> lists only those shaders.
void probe_programs() {
    std::vector<std::string> only;
    if (const char* e = std::getenv("RADICAL_PROGRAMS_SHADERS")) {
        std::stringstream ss(e);
        for (std::string n; std::getline(ss, n, ',');)
            if (!n.empty()) only.push_back(n);
    }
    serialize::AssetDatabase& db = assets::db();
    db.discover();
    std::vector<std::string> names;
    for (serialize::SerializedFile* f : db.files())
        for (const serialize::ObjectInfo& info : f->objects()) {
            if (f->object_class_id(info) != 48) continue;
            serialize::unity::Shader s;
            if (db.load(serialize::ObjectHandle{f, &info}, s) &&
                std::find(names.begin(), names.end(), s.name) == names.end())
                names.push_back(s.name);
        }
    for (const std::string& n : only)
        if (std::find(names.begin(), names.end(), n) == names.end()) names.push_back(n);  // built-in resources
    std::FILE* out = std::fopen("programs.tsv", "wb");
    if (!out) {
        check(false, "programs: programs.tsv can't be written");
        return;
    }
    std::fprintf(out, "shader\tpass\tkeywords\tvertex_sha256\tfragment_sha256\tvertex_cg_sha256\tfragment_cg_sha256\t"
                      "cg_program\tconstants\ttextures\n");
    int lines = 0, missing = 0;
    for (const std::string& n : names) {
        if (!only.empty() && std::find(only.begin(), only.end(), n) == only.end()) continue;
        render::Shader* sh = render::find_shader(n);
        if (!sh || !sh->data || !sh->data->active()) {
            missing++;
            continue;
        }
        const render::ShaderData& sd = *sh->data;
        const render::SubShader* sub = sd.active();
        for (size_t pi = 0; pi < sub->passes.size(); pi++) {
            const render::ShaderPass& pass = sub->passes[pi];
            render::expand_lazy_variants(sd, pass.vs);
            render::expand_lazy_variants(sd, pass.ps);
            for (const render::ProgramVariant& vs : pass.vs.variants)
                for (const render::ProgramVariant& ps : pass.ps.variants) {
                    if (vs.keywords != ps.keywords) continue;
                    render::ensure_variant_ready(vs, true);
                    render::ensure_variant_ready(ps, true);
                    std::string kw;
                    for (uint16_t k : vs.keywords)
                        if (k < sd.keyword_names.size()) kw += (kw.empty() ? "" : " ") + sd.keyword_names[k];
                    std::vector<std::string> kws;
                    for (uint16_t k : vs.keywords)
                        if (k < sd.keyword_names.size()) kws.push_back(sd.keyword_names[k]);
                    const render::CgProgram* cg = render::find_cg_program(n, int(pi), kws);
                    const render::PairPrograms pair = render::pair_programs(vs, ps);
                    std::vector<std::string> constants;
                    for (const render::ProgramVariant* v : {&vs, &ps})
                        for (const render::CBLayout& cb : v->cbs)
                            for (const render::CBParam& cp : cb.params)
                                if (std::find(constants.begin(), constants.end(), cp.name) == constants.end())
                                    constants.push_back(cp.name);
                    std::sort(constants.begin(), constants.end());
                    std::string cnames, tnames;
                    for (const std::string& c : constants) cnames += (cnames.empty() ? "" : " ") + c;
                    for (const render::TexBinding& t : ps.textures) tnames += (tnames.empty() ? "" : " ") + t.name;
                    // The Cg digests: the programs GXM runs instead (empty for a pass with no Cg program).
                    std::fprintf(out, "%s\t%zu\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n", n.c_str(), pi, kw.c_str(),
                                 hex(vs.sha256, 32).c_str(), hex(ps.sha256, 32).c_str(),
                                 pair.vs_cg ? hex(pair.vs_cg, 32).c_str() : "", pair.ps_cg ? hex(pair.ps_cg, 32).c_str() : "",
                                 cg ? (cg->game ? "game" : "built-in") : "", cnames.c_str(), tnames.c_str());
                    lines++;
                }
        }
    }
    std::fclose(out);
    check(lines > 0 && (only.empty() || missing == 0), "programs: %d variant pairs of %zu shaders in programs.tsv (%d not found)",
          lines, only.empty() ? names.size() : only.size(), missing);
}

void probe_objects() {
    // 1. Object::is_component() returns true only for component classes (not assets, GameObject or Object).
    {
        Object base(ClassID::Object);
        GameObject go;
        Transform tr;
        Behaviour beh(ClassID::Behaviour);
        Camera cam;
        MonoBehaviour mb;
        Behaviour al(ClassID::AudioListener);
        audio::AudioSourceComponent as;
        TextAsset ta;
        AudioClip ac;
        MonoScript ms;
        render::Material mat;
        render::Texture2D tex;
        render::Mesh mesh;
        render::Shader sh;
        render::RenderTexture rt;
        Placeholder ph_asset, ph_comp;
        ph_asset.component = false;
        ph_comp.component = true;
        const bool comps_ok = tr.is_component() && beh.is_component() && cam.is_component() && mb.is_component() &&
                              al.is_component() && as.is_component() && ph_comp.is_component();
        const bool non_comps_ok = !base.is_component() && !go.is_component() && !ta.is_component() &&
                                  !ac.is_component() && !ms.is_component() && !mat.is_component() &&
                                  !tex.is_component() && !mesh.is_component() && !sh.is_component() &&
                                  !rt.is_component() && !ph_asset.is_component();
        check(comps_ok && non_comps_ok, "objects: is_component() is true only for components, false for every asset class");
    }

    // 2. Slot reuse without tombstone growth, unique recycled ids (no stale-id collision) and O(1) destruction.
    {
        auto* first = new Placeholder();
        const uint32_t first_slot = first->slot;
        const int32_t first_id = first->instance_id;
        delete first;
        auto* second = new Placeholder();
        check(second->slot == first_slot && second->instance_id != first_id && find_object(first_id) == nullptr &&
                  find_object(second->instance_id) == second,
              "objects: destroyed slots are reused with fresh unique ids (old id stays dead)");
        delete second;

        const size_t cap_before = object_table_bytes().requested;
        for (int round = 0; round < 500; round++) {
            std::vector<Placeholder*> batch;
            for (int i = 0; i < 16; i++) batch.push_back(new Placeholder());
            for (Placeholder* p : batch) delete p;
        }
        const size_t cap_after = object_table_bytes().requested;
        check(cap_after <= cap_before + 8192,
              "objects: 8,000 create/destroy churn reuses slots without unbounded tombstone growth (%zu -> %zu bytes)",
              cap_before, cap_after);

        // O(1) class list removal: destroying from the front stays fast even with thousands of objects.
        std::vector<Placeholder*> many;
        many.reserve(4000);
        for (int i = 0; i < 4000; i++) many.push_back(new Placeholder());
        const auto t0 = std::chrono::steady_clock::now();
        for (Placeholder* p : many) delete p;
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        check(ms < 200.0, "objects: destroying 4,000 same-class objects from the front is O(1) each (%.2f ms)", ms);
    }

    // 3. set_instance_id refuses collisions without overwriting or breaking lookup on destroy.
    {
        auto* a = new Placeholder();
        auto* b = new Placeholder();
        const int32_t b_orig = b->instance_id;
        const bool ok_a = set_instance_id(a, 777001);
        const bool ok_b = set_instance_id(b, 777001);
        check(ok_a && !ok_b && a->instance_id == 777001 && b->instance_id == b_orig &&
                  find_object(777001) == a && find_object(b_orig) == b,
              "objects: set_instance_id refuses colliding ids without overwriting the existing owner");
        delete b;
        check(find_object(777001) == a, "objects: destroying the colliding object leaves the owner's id intact");
        delete a;
        check(find_object(777001) == nullptr, "objects: destroying the owner removes its moved id");
    }

    // 4. Destructors unlink GameObject, Component and Transform in either destruction order.
    {
        auto* go = new GameObject();
        auto* tr = new Transform();
        auto* cam = new Camera();
        go->add_component(tr);
        go->add_component(cam);
        delete cam;
        check(go->components.size() == 1 && go->components[0] == tr,
              "objects: ~Component unlinks itself from GameObject::components");
        delete go;
        check(tr->game_object == nullptr, "objects: ~GameObject clears Component::game_object");
        delete tr;

        auto* parent = new Transform();
        auto* child = new Transform();
        child->parent = parent;
        parent->children.push_back(child);
        delete child;
        check(parent->children.empty(), "objects: ~Transform unlinks itself from parent->children");
        auto* child2 = new Transform();
        child2->parent = parent;
        parent->children.push_back(child2);
        delete parent;
        check(child2->parent == nullptr, "objects: ~Transform clears children's parent pointers");
        delete child2;
    }

    // 5. Concurrent object creation, lookup and destruction across threads.
    {
        std::atomic<int> failures{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; t++) {
            threads.emplace_back([&] {
                for (int i = 0; i < 200; i++) {
                    auto* p = new Placeholder();
                    if (object_from_ptr(reinterpret_cast<intptr_t>(p)) != p) failures.fetch_add(1);
                    if (find_object(p->instance_id) != p) failures.fetch_add(1);
                    delete p;
                }
            });
        }
        for (std::thread& th : threads) th.join();
        check(failures.load() == 0, "objects: 4 threads creating, looking up and destroying objects concurrently (%d errors)",
              failures.load());
    }

    // 6. Icall invariants (Findings 1 and 7): lock-free current_phase_copy, no placeholder+hidden-return clash.
    {
        const std::string saved = icalls::current_phase();
        icalls::set_phase("probe-phase-check-12345");
        char full[64] = {}, tiny[8] = {};
        icalls::current_phase_copy(full, sizeof full);
        icalls::current_phase_copy(tiny, sizeof tiny);
        icalls::set_phase(saved);
        check(std::strcmp(full, "probe-phase-check-12345") == 0 && std::strcmp(tiny, "probe-p") == 0,
              "icalls: current_phase_copy returns the exact phase and truncates cleanly");

        int bad_stubs = 0;
        for (const icalls::Icall& ic : icalls::all())
            if (ic.creates_placeholder && ic.hidden_return_size != 0) bad_stubs++;
        check(bad_stubs == 0, "icalls: no stub sets both creates_placeholder and hidden_return_size (%d bad)", bad_stubs);
    }

    // 7. Registry snapshot protects object lifetime while main thread deletes the object.
    {
        auto* victim = new Placeholder();
        victim->name = "snapshot-lifetime-victim";
        std::atomic<bool> reader_holding{false}, deleted{false}, saw_deleted_while_holding{false},
            read_ok{false};
        std::thread reader([&] {
            auto snap = all_objects();
            bool found = false;
            for (Object* o : snap)
                if (o == victim) found = true;
            reader_holding.store(true, std::memory_order_release);
            // Pause while holding the snapshot; the main thread attempts to delete `victim`.
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            if (deleted.load(std::memory_order_acquire)) {
                saw_deleted_while_holding.store(true, std::memory_order_release);
            } else if (found) {
                read_ok.store(victim->name == "snapshot-lifetime-victim" && !victim->is_component(),
                              std::memory_order_release);
            }
        });
        while (!reader_holding.load(std::memory_order_acquire))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        delete victim;
        deleted.store(true, std::memory_order_release);
        reader.join();
        check(!saw_deleted_while_holding.load() && read_ok.load(),
              "objects: registry snapshot defers destruction until reader finishes (deleted_early=%d read_ok=%d)",
              int(saw_deleted_while_holding.load()), int(read_ok.load()));
    }

    // 7b. Derived objects are not published to the registry until their constructor finishes.
    {
        struct SlowObject : public Component {
            std::atomic<bool>& mid_ctor;
            std::atomic<bool>& resume_ctor;
            uint32_t sentinel = 0;
            SlowObject(std::atomic<bool>& mid, std::atomic<bool>& res)
                : Component(ClassID::Placeholder, DeferRegister{}), mid_ctor(mid), resume_ctor(res) {
                mid_ctor.store(true, std::memory_order_release);
                while (!resume_ctor.load(std::memory_order_acquire))
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                sentinel = 0x5A5A1234u;
                register_object();
            }
            ~SlowObject() override { begin_destroy(); }
        };
        std::atomic<bool> mid_ctor{false}, resume_ctor{false};
        std::atomic<SlowObject*> constructed{nullptr};
        std::thread builder([&] { constructed.store(new SlowObject(mid_ctor, resume_ctor), std::memory_order_release); });
        while (!mid_ctor.load(std::memory_order_acquire))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        const size_t count_during = live_object_count();
        resume_ctor.store(true, std::memory_order_release);
        builder.join();
        SlowObject* obj = constructed.load(std::memory_order_acquire);
        const size_t count_after = live_object_count();
        const bool visible_after = object_from_ptr(reinterpret_cast<intptr_t>(obj)) == obj &&
                                   find_object(obj->instance_id) == obj && obj->sentinel == 0x5A5A1234u;
        delete obj;
        check(count_after == count_during + 1 && visible_after,
              "objects: derived object is published only once fully constructed (during=%zu after=%zu)",
              count_during, count_after);
    }

    // 8. Phase-ring wraparound under a paused reader never returns a torn phase string.
    {
        const std::string saved = icalls::current_phase();
        static std::atomic<bool> g_hook_armed{false};
        static std::atomic<bool> g_reader_paused{false};
        static std::atomic<bool> g_writer_wrapped{false};
        g_hook_armed.store(true);
        g_reader_paused.store(false);
        g_writer_wrapped.store(false);
        auto hook = []() {
            if (!g_hook_armed.exchange(false)) return;
            g_reader_paused.store(true, std::memory_order_release);
            while (!g_writer_wrapped.load(std::memory_order_acquire))
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        };
        icalls::set_phase("AAAAAAAAAAAAAAAA");
        icalls::set_phase_read_hook_for_test(hook);
        char buf[64] = {};
        std::thread reader([&] { icalls::current_phase_copy(buf, sizeof buf); });
        while (!g_reader_paused.load(std::memory_order_acquire))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        for (int i = 0; i < 8; i++) icalls::set_phase("BBBBBBBBBBBBBBBB");
        g_writer_wrapped.store(true, std::memory_order_release);
        reader.join();
        icalls::set_phase_read_hook_for_test(nullptr);
        icalls::set_phase(saved);
        const bool untorn = std::strcmp(buf, "AAAAAAAAAAAAAAAA") == 0 ||
                            std::strcmp(buf, "BBBBBBBBBBBBBBBB") == 0 ||
                            std::strcmp(buf, "<changing>") == 0;
        check(untorn, "icalls: phase ring wraparound under paused reader is never torn (got '%s')", buf);
    }
}

// For probes in other files (player/probe_texture_pack.cpp).
void probe_check(bool ok, const std::string& line) { check(ok, "%s", line.c_str()); }
void probe_info(const std::string& line) { info("%s", line.c_str()); }
void probe_texture_pack_synthetic();
void probe_wrappers();

int run_probes(const std::string& names) {
    const std::pair<const char*, std::function<void()>> all[] = {
        {"scene", probe_scene}, {"find", probe_find}, {"resources", probe_resources}, {"audio", probe_audio},
        {"settings", probe_settings}, {"prefs", probe_prefs}, {"fields", probe_fields}, {"input", probe_input},
        {"testcalls", probe_testcalls}, {"mesh", probe_mesh}, {"batching", probe_batching}, {"png", probe_png},
        {"texture-pack", probe_texture_pack}, {"texture-pack-synthetic", probe_texture_pack_synthetic},
        {"programs", probe_programs}, {"wrappers", probe_wrappers}, {"objects", probe_objects}};
    std::vector<std::string> wanted;
    std::stringstream ss(names);
    for (std::string n; std::getline(ss, n, ',');) wanted.push_back(n);
    for (const auto& p : all) {
        bool run = false;
        // "all" leaves out the texture pack's probes and programs: texture-pack needs --texture-pack and a few
        // minutes, the synthetic one opens packs of its own, and programs writes a file.
        const bool optional = std::strncmp(p.first, "texture-pack", 12) == 0 || std::strcmp(p.first, "programs") == 0;
        for (const std::string& w : wanted) run |= (w == "all" && !optional) || w == p.first;
        if (!run) continue;
        RLOG("probe", "--- %s", p.first);
        report::note_probe(std::string("--- ") + p.first);
        p.second();
    }
    for (const std::string& w : wanted) {
        bool known = w == "all";
        for (const auto& p : all) known |= w == p.first;
        if (!known) check(false, "unknown probe '%s'", w.c_str());
    }
    RLOG("probe", "%d passed, %d failed", g_pass, g_fail);
    report::note_probe(std::to_string(g_pass) + " passed, " + std::to_string(g_fail) + " failed");
    return g_fail ? 1 : 0;
}

}  // namespace radical::player
