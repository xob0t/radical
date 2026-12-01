// Native classes of the non-render assets: TextAsset, AudioClip (data only), MonoScript.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/object.h"
#include "serialize/classes.h"

struct Il2CppClass;

namespace radical {

class TextAsset final : public Object {
public:
    TextAsset() : Object(ClassID::TextAsset, DeferRegister{}) { register_object(); }
    ~TextAsset() override { begin_destroy(); }
    std::string bytes;  // m_Script: the file's bytes, text or binary
};

// Clip metadata as serialized. No decoding or playback: the audio engine comes later.
class AudioClip final : public Object {
public:
    AudioClip() : Object(ClassID::AudioClip, DeferRegister{}) { register_object(); }
    ~AudioClip() override { begin_destroy(); }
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
    // Sample frames, read from the FSB5 header on first use; -1 when unknown.
    int64_t samples();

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

}  // namespace radical
