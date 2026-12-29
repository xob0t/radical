// Native classes of the non-render assets: TextAsset, AudioClip (data only), MonoScript.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/object.h"
#include "serialize/classes.h"

struct Il2CppClass;

namespace radical::serialize {
class SerializedFile;
}

namespace radical {

class TextAsset final : public Object {
public:
    TextAsset() : Object(ClassID::TextAsset, DeferRegister{}) { register_object(); }
    ~TextAsset() override { begin_destroy(); }
    void on_retire() override {
        std::string().swap(bytes);
        lazy_file = nullptr;
        lazy_offset = 0;
        lazy_size = 0;
    }
    std::string bytes;  // m_Script: populated for runtime-created or small serialized TextAssets
    // Lazy file backing for large serialized TextAssets (avoids pinning multi-MB blobs in C heap).
    const serialize::SerializedFile* lazy_file = nullptr;
    uint64_t lazy_offset = 0;
    uint32_t lazy_size = 0;

    bool is_lazy() const { return lazy_file != nullptr; }
    size_t byte_size() const { return lazy_file ? size_t(lazy_size) : bytes.size(); }
    bool read_bytes(void* dst, size_t max_len) const;
    bool read_slice(uint64_t rel_offset, void* dst, size_t len) const;
};

// Clip metadata as serialized. No decoding or playback: the audio engine comes later.
class AudioClip final : public Object {
public:
    AudioClip() : Object(ClassID::AudioClip, DeferRegister{}) { register_object(); }
    ~AudioClip() override;
    void on_retire() override;
    int32_t load_type = 0;  // AudioClipLoadType: 0 DecompressOnLoad, 1 CompressedInMemory, 2 Streaming
    int32_t channels = 0;
    int32_t frequency = 0;
    int32_t bits_per_sample = 0;
    float length = 0;  // seconds
    bool preload_audio_data = true;
    bool load_in_background = false;
    bool ambisonic = false;
    int32_t compression_format = 0;
    serialize::unity::StreamRef resource;  // the FSB5 bank in a .resource file
    const serialize::SerializedFile* resource_file = nullptr;  // owning SerializedFile (for bundle-scoped streams)
    // Sample frames, read from the FSB5 header on first use; -1 when unknown.
    int64_t samples();
    void set_samples(int64_t n) { samples_ = n; }

private:
    int64_t samples_ = -2;  // -2: not read yet
};

class MonoScript final : public Object {
public:
    MonoScript() : Object(ClassID::MonoScript, DeferRegister{}) { register_object(); }
    ~MonoScript() override { begin_destroy(); }
    std::string class_name;
    std::string name_space;
    std::string assembly_name;
    int32_t execution_order = 0;
    Il2CppClass* script_class = nullptr;  // the class it names, null if the build lacks it
};

RADICAL_OBJECT_CAST_CLASS_ID(TextAsset, ClassID::TextAsset);
RADICAL_OBJECT_CAST_CLASS_ID(AudioClip, ClassID::AudioClip);
RADICAL_OBJECT_CAST_CLASS_ID(MonoScript, ClassID::MonoScript);

}  // namespace radical
