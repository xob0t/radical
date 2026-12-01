// The platform layer on the PS Vita (vitasdk); see platform.h.
#include "core/platform.h"

#include <malloc.h>
#include <psp2/apputil.h>
#include <psp2/system_param.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include <cstring>

#include "core/language.h"
#include "core/log.h"

namespace radical::platform {

namespace {

uint64_t start_us() {
    static const uint64_t t = sceKernelGetProcessTimeWide();
    return t;
}

}  // namespace

double now() {
    const uint64_t start = start_us();  // first: the first call must not read the clock before it
    return double(sceKernelGetProcessTimeWide() - start) * 1e-6;
}

// The kernel's process time counts from the process's creation.
double process_age_ms() { return double(sceKernelGetProcessTimeWide()) * 1e-3; }

void sleep_until(double deadline) {
    for (;;) {
        double left = deadline - now();
        if (left <= 0) return;
        // The kernel's delay is good to about a tick (0.1 ms); spin only for the last bit.
        if (left > 0.0003) sceKernelDelayThread(SceUInt(left * 1e6) - 200);
        else sceKernelDelayThread(0);
    }
}

void wait_for_events(int ms) { sceKernelDelayThread(SceUInt(ms) * 1000); }

ProcessMemory process_memory() {
    // The C heap: what newlib took from its heap block so far, and what is allocated in it.
    // Device memory (CDRAM, the GXM heaps) is counted by the GXM backend.
    ProcessMemory m;
    struct mallinfo mi = mallinfo();
    m.private_bytes = int64_t(mi.arena);
    m.working_set = int64_t(mi.uordblks);
    return m;
}

std::string process_memory_error() { return std::string(); }

bool make_dir(const std::string& path) {
    sceIoMkdir(path.c_str(), 0777);
    SceIoStat st;
    return sceIoGetstat(path.c_str(), &st) >= 0 && SCE_S_ISDIR(st.st_mode);
}

void display_modes(std::vector<DisplayMode>& modes, DisplayMode& current) {
    current = {960, 544, 60};
    modes.push_back(current);
}

bool window_client_limit(int&, int&) { return false; }

// language::from_vita_lang's table is in SceSystemParamLang's order.
static_assert(SCE_SYSTEM_PARAM_LANG_JAPANESE == 0 && SCE_SYSTEM_PARAM_LANG_CHINESE_S == 11 &&
                  SCE_SYSTEM_PARAM_LANG_PORTUGUESE_BR == 17 && SCE_SYSTEM_PARAM_LANG_TURKISH == 19,
              "SceSystemParamLang changed; update core/language.cpp");

int32_t system_language() {
    // The system parameters need the AppUtil library started; read once.
    static const int32_t language = [] {
        SceAppUtilInitParam init;
        SceAppUtilBootParam boot;
        std::memset(&init, 0, sizeof init);
        std::memset(&boot, 0, sizeof boot);
        sceAppUtilInit(&init, &boot);  // an error if something started it already, which is fine
        int lang = 0;
        int rc = sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_LANG, &lang);
        if (rc < 0) {
            RWARN("platform", "sceAppUtilSystemParamGetInt(LANG) failed (0x%08x); systemLanguage is Unknown", unsigned(rc));
            return int32_t(language::Unknown);
        }
        return int32_t(language::from_vita_lang(lang));
    }();
    return language;
}

const char* target() { return "vita"; }

}  // namespace radical::platform
