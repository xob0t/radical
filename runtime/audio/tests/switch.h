// Host-only stand-in for libnx audout. The test controls buffer returns and service failures.
#pragma once
#include <cstdint>

using Result = uint32_t;
#define R_FAILED(rc) ((rc) != 0)
#define R_SUCCEEDED(rc) ((rc) == 0)
#define KERNELRESULT(name) KernelError_##name
constexpr Result KernelError_TimedOut = 117;
constexpr int PcmFormat_Int16 = 2;
struct AudioOutBuffer {
    AudioOutBuffer* next;
    void* buffer;
    uint64_t buffer_size, data_size, data_offset;
};
inline int starts, stops, exits;
inline Result start_result;
inline Result audoutInitialize() { return 0; }
inline unsigned audoutGetSampleRate() { return 48000; }
inline unsigned audoutGetChannelCount() { return 2; }
inline int audoutGetPcmFormat() { return PcmFormat_Int16; }
inline Result audoutStartAudioOut() { ++starts; return start_result; }
inline Result audoutStopAudioOut() { ++stops; return 0; }
inline void audoutExit() { ++exits; }
Result audoutWaitPlayFinish(AudioOutBuffer**, uint32_t*, uint64_t);
Result audoutAppendAudioOutBuffer(AudioOutBuffer*);
