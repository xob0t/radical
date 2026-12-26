#include <switch.h>
#include <algorithm>

#include "audio/mixer.h"
#include "audio/output.h"
#include "test_assert.h"

namespace {
std::atomic<bool> quit;
int waits, appends;
bool muted;
AudioOutBuffer* pages[2];
}

Result audoutWaitPlayFinish(AudioOutBuffer** page, uint32_t* count, uint64_t timeout) {
    TEST_EQ(appends, 2, "both pages submitted before waiting");
    TEST_EQ(timeout, 100000000u, "100 ms in nanoseconds");
    if (++waits == 1) return KERNELRESULT(TimedOut);
    *page = pages[1];  // require the exact returned page, even out of order
    *count = 1;
    return 0;
}

Result audoutAppendAudioOutBuffer(AudioOutBuffer* page) {
    TEST_CHECK(uintptr_t(page->buffer) % 4096 == 0 && page->buffer_size == 4096 && page->data_size == 4096 &&
               page->data_offset == 0, "one aligned PCM page");
    if (appends < 2) pages[appends] = page;
    else TEST_CHECK(page == pages[1] && waits == 2, "only the released page is reused");
    const auto* pcm = static_cast<int16_t*>(page->buffer);
    if (muted) {
        TEST_CHECK(std::all_of(pcm, pcm + 2048, [](int16_t v) { return !v; }), "device-silent writes silence");
    } else {
        TEST_CHECK(pcm[0] == 8192 && pcm[1] == -4096, "stereo PCM16 conversion and channel order");
    }
    if (++appends == 3) quit = true;
    return 0;
}

int main() {
    using namespace radical::audio;
    for (bool silent : {false, true}) {
        muted = silent;
        quit = false;
        waits = appends = 0;
        auto device = make_device_output(silent, 512);
        int rate = 44100;
        TEST_CHECK(device->open(rate) && rate == 48000, "audout selects 48 kHz");
        MixerConfig config;
        config.frame_driven = true;
        config.block = 512;
        Mixer mixer(config);
        Source source;
        source.clip = ClipAudio::from_pcm16("stereo", {8192, -4096, 8192, -4096}, 2, rate);
        source.loop = true;
        mixer.play(source);
        device->run(mixer, quit);
        TEST_CHECK(pages[0] != pages[1] && pages[0]->buffer != pages[1]->buffer, "two distinct pages");
        TEST_EQ(mixer.dsp_frames(), 3072, "timeout does not render an extra block");
        device->close();
    }
    start_result = 1;
    int rate = 44100;
    TEST_CHECK(!make_device_output(false, 1024)->open(rate) && rate == 44100, "open failure allows null fallback");
    TEST_CHECK(starts == 3 && stops == 2 && exits == 3, "each successful service init is closed once");
    return radical::test::summary("switch audio");
}
