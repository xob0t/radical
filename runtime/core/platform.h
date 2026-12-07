// What the engine needs from the operating system besides files, graphics, audio and input:
// clocks, sleeping, the process's memory figures and the display. One implementation per
// platform: platform_win32.cpp (PC) and platform_vita.cpp (sceKernel, vitasdk).
//
// Threads: the engine's own threads, which never run managed code (the audio output, the mixer's
// streamer, the texture pack's loader), are core/native_thread.h's NativeThread. On the Vita that
// is a kernel thread with ordinary attributes and its own stack size, outside the GC's wrap of
// sceKernelCreateThread. Other std::threads run on vitasdk's pthreads, whose default stack is tiny,
// so the Vita hosts raise every such thread's stack to a safe minimum (a link-time wrap of
// sceKernelCreateThread).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace radical::platform {

// Monotonic seconds since the first call in the process (the first call returns about 0).
double now();
// Milliseconds since the process was created (before the first now()); -1 if unknown.
double process_age_ms();
// Sleeps until now() reaches `deadline`, to within about 0.1 ms on PC (a coarse sleep, then a
// spin). Returns at once when the deadline has passed.
void sleep_until(double deadline);
// Waits up to `ms` milliseconds for window or system events (PC: window messages arriving).
void wait_for_events(int ms);

// Process memory, for the stats log. A figure is negative when the platform can't read it.
struct ProcessMemory {
    int64_t private_bytes = -1;  // PC: private commit; Vita: the C heap's arena (newlib)
    int64_t working_set = -1;    // PC: resident pages; Vita: what is allocated in that arena
};
ProcessMemory process_memory();
// What a failed read means, for one warning in the log (empty if nothing failed).
std::string process_memory_error();
// Bytes of the C heap that are sure to be free, for work that may be skipped when memory is short (the audio
// engine's primes). PS Vita: newlib's heap block less what malloc has taken from it so far (its arena, read
// without the malloc lock; free chunks inside the arena aren't counted, so this errs low). -1 where the C heap
// has no fixed size (PC): nothing to check.
int64_t c_heap_free_bytes();

// Creates one directory (its parent must exist). False if it doesn't exist afterwards.
bool make_dir(const std::string& path);

struct DisplayMode {
    int width = 0, height = 0;
    uint32_t hz = 0;
};
// The display's modes (any order, may repeat) and the current one. The Vita has one: 960x544.
void display_modes(std::vector<DisplayMode>& modes, DisplayMode& current);
// The largest client size a shown window (or fixed display) can have (on desktop, the work area
// less the window frame; on fixed-display consoles, the native display size). False when there's
// no such limit.
bool window_client_limit(int& max_w, int& max_h);
// True on platforms with a single fixed hardware display (e.g. PS Vita 960x544) whose swapchain
// cannot resize, so Screen.SetResolution must not inflate or change the reported screen size.
bool fixed_display();

// The user's language as Unity's SystemLanguage (core/language.h), for Application.systemLanguage. PC: the user's
// UI language (GetUserDefaultUILanguage). Vita: the system language (sceAppUtilSystemParamGetInt).
int32_t system_language();

// Which host Radical is built for: "pc" on PC, "vita" on the PS Vita (Radical.Runtime.Target).
const char* target();

}  // namespace radical::platform
