// The real device on Windows: WASAPI shared mode, event driven, on the default render device.
// The mixer runs at the device's mix rate; stereo goes to the first two channels.
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "audio/mixer.h"
#include "audio/output.h"
#include "core/log.h"

namespace radical::audio {

namespace {

// GUIDs spelled out, so nothing depends on libuuid's set.
const CLSID kCLSID_MMDeviceEnumerator = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
const IID kIID_IMMDeviceEnumerator = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
const IID kIID_IAudioClient = {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
const IID kIID_IAudioRenderClient = {0xF294ACFC, 0x3146, 0x4483, {0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2}};
const IID kIID_ISimpleAudioVolume = {0x87CE5498, 0x68D6, 0x44E5, {0x92, 0x15, 0x6D, 0xA4, 0x7E, 0xF8, 0x83, 0xD8}};
const GUID kSubtypeFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
const GUID kSubtypePcm = {0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

template <class T>
void release(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

class WasapiOutput : public Output {
public:
    explicit WasapiOutput(bool silent) : silent_(silent) {}
    ~WasapiOutput() override { close(); }

    bool open(int& rate) override {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        com_ = SUCCEEDED(hr);
        hr = CoCreateInstance(kCLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL, kIID_IMMDeviceEnumerator,
                              reinterpret_cast<void**>(&enumerator_));
        if (FAILED(hr)) return fail("no device enumerator", hr);
        hr = enumerator_->GetDefaultAudioEndpoint(eRender, eConsole, &device_);
        if (FAILED(hr)) return fail("no default render device", hr);
        hr = device_->Activate(kIID_IAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client_));
        if (FAILED(hr)) return fail("cannot activate the audio client", hr);
        hr = client_->GetMixFormat(&format_);
        if (FAILED(hr)) return fail("no mix format", hr);
        channels_ = format_->nChannels;
        bits_ = format_->wBitsPerSample;
        is_float_ = format_->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
        if (format_->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
            auto* ext = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(format_);
            is_float_ = IsEqualGUID(ext->SubFormat, kSubtypeFloat);
            if (!is_float_ && !IsEqualGUID(ext->SubFormat, kSubtypePcm)) return fail("unsupported mix format", E_FAIL);
        }
        if (!(is_float_ && bits_ == 32) && !(!is_float_ && (bits_ == 16 || bits_ == 32)))
            return fail("unsupported mix sample format", E_FAIL);
        // 40 ms of buffer, event driven.
        const REFERENCE_TIME duration = 400000;
        // The silent test mode uses a session of its own that Windows doesn't remember, so
        // muting it touches nothing the user sees in the volume mixer.
        GUID session{};
        DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
        if (silent_) {
            CoCreateGuid(&session);
            flags |= AUDCLNT_STREAMFLAGS_NOPERSIST;
        }
        hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, duration, 0, format_, silent_ ? &session : nullptr);
        if (FAILED(hr)) return fail("Initialize failed", hr);
        event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event_ || FAILED(client_->SetEventHandle(event_))) return fail("SetEventHandle failed", E_FAIL);
        hr = client_->GetBufferSize(&buffer_frames_);
        if (FAILED(hr)) return fail("GetBufferSize failed", hr);
        hr = client_->GetService(kIID_IAudioRenderClient, reinterpret_cast<void**>(&render_));
        if (FAILED(hr)) return fail("no render client", hr);
        if (silent_) {
            ISimpleAudioVolume* vol = nullptr;
            if (FAILED(client_->GetService(kIID_ISimpleAudioVolume, reinterpret_cast<void**>(&vol))) || !vol ||
                FAILED(vol->SetMute(TRUE, nullptr)) || FAILED(vol->SetMasterVolume(0.0f, nullptr))) {
                release(vol);
                return fail("silent test mode: cannot mute the session", E_FAIL);
            }
            release(vol);
        }
        rate = int(format_->nSamplesPerSec);
        RLOG("audio", "device: WASAPI shared, %d Hz, %d channels, %d-bit %s, buffer %u frames%s", rate, channels_,
             bits_, is_float_ ? "float" : "PCM", buffer_frames_, silent_ ? " (silent test mode: muted, zeros)" : "");
        return true;
    }

    void run(Mixer& mixer, const std::atomic<bool>& quit) override {
        if (FAILED(client_->Start())) {
            RERROR_NOWAIT("audio", "device: Start failed; mixing on the wall clock instead");
            make_null_output()->run(mixer, quit);
            return;
        }
        started_ = true;
        Port port(*this);
        run_device_loop(mixer, quit, port);
    }

    void close() override {
        if (client_ && started_) client_->Stop();
        started_ = false;
        release(render_);
        release(client_);
        release(device_);
        release(enumerator_);
        if (format_) CoTaskMemFree(format_), format_ = nullptr;
        if (event_) CloseHandle(event_), event_ = nullptr;
        if (com_) CoUninitialize(), com_ = false;
    }

    const char* name() const override { return silent_ ? "device (silent test)" : "device"; }

private:
    // WASAPI calls as the shared device loop sees them. Device invalidated, removed or any other
    // failure of padding, GetBuffer (but a transient buffer error) or ReleaseBuffer is Lost.
    class Port : public DevicePort {
    public:
        explicit Port(WasapiOutput& o) : o_(o) {}
        bool wait(int timeout_ms) override { return WaitForSingleObject(o_.event_, DWORD(timeout_ms)) == WAIT_OBJECT_0; }
        Status free_frames(uint32_t& frames) override {
            UINT32 padding = 0;
            const HRESULT hr = o_.client_->GetCurrentPadding(&padding);
            if (FAILED(hr)) return lost("GetCurrentPadding", hr);
            frames = o_.buffer_frames_ > padding ? o_.buffer_frames_ - padding : 0;
            return Status::Ok;
        }
        Status begin(uint32_t frames, void*& buffer) override {
            BYTE* data = nullptr;
            const HRESULT hr = o_.render_->GetBuffer(frames, &data);
            if (hr == AUDCLNT_E_BUFFER_TOO_LARGE || hr == AUDCLNT_E_BUFFER_ERROR) return Status::Retry;
            if (FAILED(hr)) return lost("GetBuffer", hr);
            buffer = data;
            return Status::Ok;
        }
        void convert(const float* mix, void* buffer, uint32_t frames) override {
            if (!o_.silent_) o_.convert(mix, static_cast<BYTE*>(buffer), frames);
        }
        Status end(uint32_t frames) override {
            const HRESULT hr = o_.render_->ReleaseBuffer(frames, o_.silent_ ? AUDCLNT_BUFFERFLAGS_SILENT : 0);
            if (FAILED(hr)) return lost("ReleaseBuffer", hr);
            return Status::Ok;
        }
        const char* last_error() const override { return error_; }

    private:
        Status lost(const char* call, HRESULT hr) {
            std::snprintf(error_, sizeof error_, "%s failed (0x%08lx%s)", call, (unsigned long)hr,
                          hr == AUDCLNT_E_DEVICE_INVALIDATED ? ", device invalidated" : "");
            return Status::Lost;
        }
        WasapiOutput& o_;
        char error_[96] = "";
    };

    bool fail(const char* what, HRESULT hr) {
        RWARN("audio", "device: %s (0x%08lx)", what, (unsigned long)hr);
        close();
        return false;
    }

    void convert(const float* mix, BYTE* out, UINT32 frames) const {
        for (UINT32 i = 0; i < frames; i++) {
            for (int c = 0; c < channels_; c++) {
                float v = c < 2 ? mix[2 * i + c] : 0.0f;
                if (channels_ == 1) v = 0.5f * (mix[2 * i] + mix[2 * i + 1]);
                v = v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v;
                const size_t k = size_t(i) * channels_ + c;
                if (is_float_) reinterpret_cast<float*>(out)[k] = v;
                else if (bits_ == 16) reinterpret_cast<int16_t*>(out)[k] = int16_t(v * 32767.0f);
                else reinterpret_cast<int32_t*>(out)[k] = int32_t(double(v) * 2147483647.0);
            }
        }
    }

    bool silent_;
    bool com_ = false, started_ = false;
    IMMDeviceEnumerator* enumerator_ = nullptr;
    IMMDevice* device_ = nullptr;
    IAudioClient* client_ = nullptr;
    IAudioRenderClient* render_ = nullptr;
    WAVEFORMATEX* format_ = nullptr;
    HANDLE event_ = nullptr;
    UINT32 buffer_frames_ = 0;
    int channels_ = 2, bits_ = 32;
    bool is_float_ = true;
};

}  // namespace

std::unique_ptr<Output> make_device_output(bool silent, int) { return std::make_unique<WasapiOutput>(silent); }

}  // namespace radical::audio
