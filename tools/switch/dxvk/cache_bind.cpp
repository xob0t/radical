// Mesa Switch 0ff52079, nouveau_horizon_channel.c. Before the first engine
// initialization, the driver's acquire packet already invalidates the 3D
// texture cache. An explicit SET_OBJECT makes subchannel 0 valid at that point.
// Each channel's 64 KiB command arena advances by the returned word count and
// checks the end offset. This is the channel builder's external call only,
// not the inline fixed-size acquire inside a full barrier in the same object.
#include <cstdint>

extern "C" uint32_t __real_nouveau_horizon_gm20b_build_cache_acquire(uint32_t* commands);

extern "C" uint32_t __wrap_nouveau_horizon_gm20b_build_cache_acquire(uint32_t* commands) {
    commands[0] = 0x20010000;  // Incrementing packet, subchannel 0, method SET_OBJECT, one argument.
    commands[1] = 0xb197;      // GM20B Maxwell 3D class.
    return 2 + __real_nouveau_horizon_gm20b_build_cache_acquire(commands + 2);
}
