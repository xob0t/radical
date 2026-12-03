// Clean-room PS Vita native trophy runtime (SceNpTrophy + SceNpTrophySetupDialog).
// See runtime/core/trophy.h for the contract.
#ifdef __vita__

#include "core/trophy.h"

#include <psp2/io/stat.h>
#include <psp2/sysmodule.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>

#include "core/log.h"
#include "core/native_thread.h"
#include "core/vita_np_trophy_abi.h"

namespace radical::trophy {

namespace {

constexpr int32_t kMaxTrophies = 128;

enum class State : uint8_t {
    Disabled = 0,
    SetupRunning = 1,
    Ready = 2,
};

std::mutex g_mu;
std::condition_variable g_cv;
std::mutex g_handle_mu;

State g_state = State::Disabled;
bool g_stop = false;
bool g_suspended = false;
uint32_t g_unlocked_mask[4] = {};
uint32_t g_queued_mask[4] = {};
std::deque<int32_t> g_pending_queue;

std::atomic<bool> g_setup_running{false};
std::atomic<bool> g_stopping{false};
std::atomic<SceNpTrophyHandle> g_active_handle{abi::kInvalidHandle};

SceNpTrophyContext g_ctx = abi::kInvalidContext;
bool g_loaded_np = false;
bool g_loaded_trophy = false;
bool g_inited_np = false;
bool g_inited_trophy = false;

platform::NativeThread g_worker;

bool mask_get(const uint32_t mask[4], int32_t id) {
    return (mask[id >> 5] & (uint32_t(1) << (id & 31))) != 0;
}

void mask_set(uint32_t mask[4], int32_t id) {
    mask[id >> 5] |= (uint32_t(1) << (id & 31));
}

void mask_clear(uint32_t mask[4], int32_t id) {
    mask[id >> 5] &= ~(uint32_t(1) << (id & 31));
}

bool is_upper_alnum(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

bool parse_comm_id(const char* s, SceNpCommunicationId& out) {
    if (!s || std::strlen(s) != 12) return false;
    for (int i = 0; i < 9; i++) {
        if (!is_upper_alnum(s[i])) return false;
    }
    if (s[9] != '_' || !is_digit(s[10]) || !is_digit(s[11])) return false;
    if (std::strncmp(s, "NPWR", 4) == 0) {
        RWARN("trophy", "refusing retail NPWR* comm ID '%s' to protect retail trophy databases", s);
        return false;
    }
    std::memset(&out, 0, sizeof out);
    std::memcpy(out.data, s, 9);
    out.term = '\0';
    out.num = static_cast<SceUChar8>((s[10] - '0') * 10 + (s[11] - '0'));
    out.dummy = 0;
    return true;
}

bool is_verify_error(SceInt32 rc) {
    return rc == abi::kTrophyErrorCommSignVerifyFailed || rc == abi::kTrophyErrorTrpVerifyFailed;
}

void cleanup_context_and_modules() {
    if (g_ctx != abi::kInvalidContext) {
        sceNpTrophyDestroyContext(g_ctx);
        g_ctx = abi::kInvalidContext;
    }
    if (g_inited_trophy) {
        sceNpTrophyTerm();
        g_inited_trophy = false;
    }
    if (g_inited_np) {
        sceNpTerm();
        g_inited_np = false;
    }
    if (g_loaded_trophy) {
        sceSysmoduleUnloadModule(SCE_SYSMODULE_NP_TROPHY);
        g_loaded_trophy = false;
    }
    if (g_loaded_np) {
        sceSysmoduleUnloadModule(SCE_SYSMODULE_NP);
        g_loaded_np = false;
    }
}

bool acquire_handle(SceNpTrophyHandle& out_handle) {
    out_handle = abi::kInvalidHandle;
    SceNpTrophyHandle h = abi::kInvalidHandle;
    const SceInt32 r = sceNpTrophyCreateHandle(&h);
    if (r < 0) {
        if (!g_stopping.load(std::memory_order_acquire))
            RWARN("trophy", "sceNpTrophyCreateHandle failed: 0x%08X", unsigned(r));
        return false;
    }
    {
        std::lock_guard<std::mutex> hlk(g_handle_mu);
        if (g_stopping.load(std::memory_order_acquire)) {
            sceNpTrophyDestroyHandle(h);
            return false;
        }
        g_active_handle.store(h, std::memory_order_release);
    }
    out_handle = h;
    return true;
}

void release_handle(SceNpTrophyHandle h) {
    std::lock_guard<std::mutex> hlk(g_handle_mu);
    g_active_handle.store(abi::kInvalidHandle, std::memory_order_release);
    sceNpTrophyDestroyHandle(h);
}

void worker_loop() {
    // 1. Seed the local unlock bitmask from the system trophy database.
    if (!g_stopping.load(std::memory_order_acquire)) {
        SceNpTrophyHandle h = abi::kInvalidHandle;
        if (acquire_handle(h)) {
            SceNpTrophyFlagArray flags{};
            SceSize count = 0;
            const SceInt32 r = sceNpTrophyGetTrophyUnlockState(g_ctx, h, &flags, &count);
            release_handle(h);
            if (r >= 0) {
                int already = 0;
                {
                    std::lock_guard<std::mutex> lk(g_mu);
                    for (int i = 0; i < 4; i++) {
                        g_unlocked_mask[i] |= flags.flagBits[i];
                        already += __builtin_popcount(g_unlocked_mask[i]);
                    }
                }
                RLOG("trophy", "ready: %u trophies in set, %d already unlocked", unsigned(count), already);
            } else if (!g_stopping.load(std::memory_order_acquire)) {
                RWARN("trophy", "sceNpTrophyGetTrophyUnlockState failed: 0x%08X", unsigned(r));
            }
        }
    }

    // 2. Drain unlock requests off the main thread; pause while suspended.
    for (;;) {
        int32_t id = -1;
        {
            std::unique_lock<std::mutex> lk(g_mu);
            g_cv.wait(lk, [] { return g_stop || (!g_suspended && !g_pending_queue.empty()); });
            if (g_stop) break;
            id = g_pending_queue.front();
            g_pending_queue.pop_front();
            if (id < 0 || id >= kMaxTrophies || mask_get(g_unlocked_mask, id)) {
                if (id >= 0 && id < kMaxTrophies) mask_clear(g_queued_mask, id);
                continue;
            }
        }

        SceNpTrophyHandle h = abi::kInvalidHandle;
        if (!acquire_handle(h)) {
            std::lock_guard<std::mutex> lk(g_mu);
            mask_clear(g_queued_mask, id);
            if (g_stop) break;
            continue;
        }

        SceNpTrophyId plat_id = abi::kInvalidTrophyId;
        const SceInt32 r = sceNpTrophyUnlockTrophy(g_ctx, h, id, &plat_id);
        release_handle(h);

        {
            std::lock_guard<std::mutex> lk(g_mu);
            mask_clear(g_queued_mask, id);
            if (r >= 0) {
                mask_set(g_unlocked_mask, id);
                if (plat_id >= 0 && plat_id < kMaxTrophies) mask_set(g_unlocked_mask, plat_id);
            } else if (r == abi::kTrophyErrorTrophyAlreadyUnlocked) {
                mask_set(g_unlocked_mask, id);
            }
        }

        if (r >= 0) {
            if (plat_id >= 0 && plat_id < kMaxTrophies)
                RLOG("trophy", "unlocked trophy %d (and platinum %d)", int(id), int(plat_id));
            else
                RLOG("trophy", "unlocked trophy %d", int(id));
        } else if (r == abi::kTrophyErrorTrophyAlreadyUnlocked) {
            // Already unlocked in the system DB; cached in g_unlocked_mask above.
        } else if (r == abi::kTrophyErrorPlatinumCannotUnlock) {
            // Platinum trophies are awarded automatically by SceNpTrophy when all other trophies unlock.
        } else if (!g_stopping.load(std::memory_order_acquire)) {
            RWARN("trophy", "sceNpTrophyUnlockTrophy(%d) failed: 0x%08X", int(id), unsigned(r));
        }
    }
}

}  // namespace

void init(const char* np_comm_id) {
    if (!np_comm_id || !*np_comm_id) return;

    if (const char* env = std::getenv("RADICAL_TROPHIES"); env && std::strcmp(env, "0") == 0) {
        RLOG("trophy", "disabled via RADICAL_TROPHIES=0");
        return;
    }

    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_state != State::Disabled) return;
    }

    SceNpCommunicationId comm_id{};
    if (!parse_comm_id(np_comm_id, comm_id)) {
        RWARN("trophy", "invalid np_comm_id '%s'; expected 9 uppercase alphanumerics + _XX (non-NPWR); trophies disabled",
              np_comm_id);
        return;
    }

    const std::string trp_path = std::string("app0:sce_sys/trophy/") + np_comm_id + "/TROPHY.TRP";
    SceIoStat st{};
    if (sceIoGetstat(trp_path.c_str(), &st) < 0 || SCE_S_ISDIR(st.st_mode)) {
        RLOG("trophy", "%s not present; trophies disabled", trp_path.c_str());
        return;
    }

    if (sceSysmoduleIsLoaded(SCE_SYSMODULE_NP) != SCE_SYSMODULE_LOADED) {
        const int r = sceSysmoduleLoadModule(SCE_SYSMODULE_NP);
        if (r < 0) {
            RWARN("trophy", "sceSysmoduleLoadModule(NP) failed: 0x%08X; trophies disabled", unsigned(r));
            return;
        }
        g_loaded_np = true;
    }
    if (sceSysmoduleIsLoaded(SCE_SYSMODULE_NP_TROPHY) != SCE_SYSMODULE_LOADED) {
        const int r = sceSysmoduleLoadModule(SCE_SYSMODULE_NP_TROPHY);
        if (r < 0) {
            RWARN("trophy", "sceSysmoduleLoadModule(NP_TROPHY) failed: 0x%08X; trophies disabled", unsigned(r));
            cleanup_context_and_modules();
            return;
        }
        g_loaded_trophy = true;
    }

    SceInt32 r = sceNpInit(nullptr, nullptr);
    if (r >= 0) {
        g_inited_np = true;
    } else if (r != abi::kNpErrorAlreadyInitialized && r != abi::kNpManagerErrorAlreadyInitialized) {
        RWARN("trophy", "sceNpInit failed: 0x%08X; trophies disabled", unsigned(r));
        cleanup_context_and_modules();
        return;
    }

    r = sceNpTrophyInit(nullptr);
    if (r >= 0) {
        g_inited_trophy = true;
    } else if (r != abi::kTrophyErrorAlreadyInitialized) {
        RWARN("trophy", "sceNpTrophyInit failed: 0x%08X; trophies disabled", unsigned(r));
        cleanup_context_and_modules();
        return;
    }

    SceNpCommunicationSignature zero_sig{};
    SceNpTrophyContext ctx = abi::kInvalidContext;
    r = sceNpTrophyCreateContext(&ctx, &comm_id, &zero_sig, 0);
    if (r < 0) {
        if (is_verify_error(r)) {
            RWARN("trophy",
                  "sceNpTrophyCreateContext(%s) failed: 0x%08X (signature/TRP verification failed; install the NoTrpDrm "
                  "taiHEN plugin under *main in ur0:tai/config.txt for homebrew trophies); trophies disabled",
                  np_comm_id, unsigned(r));
        } else {
            RWARN("trophy", "sceNpTrophyCreateContext(%s) failed: 0x%08X; trophies disabled", np_comm_id, unsigned(r));
        }
        cleanup_context_and_modules();
        return;
    }
    g_ctx = ctx;

    SceNpTrophySetupDialogParam param{};
    _sceCommonDialogSetMagicNumber(&param.commonParam);
    param.sdkVersion = PSP2_SDK_VERSION;
    param.context = g_ctx;
    param.options = 0;

    r = sceNpTrophySetupDialogInit(&param);
    if (r < 0) {
        if (r == static_cast<SceInt32>(SCE_COMMON_DIALOG_ERROR_NOT_CONFIGURED)) {
            RWARN("trophy", "sceNpTrophySetupDialogInit failed: 0x%08X (CommonDialog not configured); trophies disabled",
                  unsigned(r));
        } else {
            RWARN("trophy", "sceNpTrophySetupDialogInit failed: 0x%08X; trophies disabled", unsigned(r));
        }
        cleanup_context_and_modules();
        return;
    }

    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_stop = false;
        g_suspended = false;
        std::memset(g_unlocked_mask, 0, sizeof g_unlocked_mask);
        std::memset(g_queued_mask, 0, sizeof g_queued_mask);
        g_pending_queue.clear();
        g_state = State::SetupRunning;
    }
    g_stopping.store(false, std::memory_order_release);
    g_setup_running.store(true, std::memory_order_release);
    RLOG("trophy", "setup dialog started for %s", np_comm_id);
}

bool is_setup_running() {
    return g_setup_running.load(std::memory_order_acquire);
}

void poll_setup() {
    if (!g_setup_running.load(std::memory_order_acquire)) return;

    const SceCommonDialogStatus status = sceNpTrophySetupDialogGetStatus();
    if (status != SCE_COMMON_DIALOG_STATUS_FINISHED) return;

    SceNpTrophySetupDialogResult res{};
    const SceInt32 gr = sceNpTrophySetupDialogGetResult(&res);
    sceNpTrophySetupDialogTerm();
    g_setup_running.store(false, std::memory_order_release);

    if (gr < 0 || res.result != SCE_COMMON_DIALOG_RESULT_OK) {
        const SceInt32 err = gr < 0 ? gr : res.result;
        if (is_verify_error(err)) {
            RWARN("trophy",
                  "trophy setup dialog failed: 0x%08X (signature/TRP verification failed; install the NoTrpDrm taiHEN "
                  "plugin under *main in ur0:tai/config.txt for homebrew trophies); trophies disabled",
                  unsigned(err));
        } else {
            RWARN("trophy", "trophy setup dialog did not succeed (getResult=0x%08X, result=0x%08X); trophies disabled",
                  unsigned(gr), unsigned(res.result));
        }
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_state = State::Disabled;
            g_pending_queue.clear();
            std::memset(g_queued_mask, 0, sizeof g_queued_mask);
        }
        cleanup_context_and_modules();
        return;
    }

    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_state = State::Ready;
    }

    if (!g_worker.start("radical_trophy", worker_loop, 128 * 1024, platform::NativeThread::Priority::Low)) {
        RERROR("trophy", "failed to start native trophy worker thread; trophies disabled");
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_state = State::Disabled;
            g_pending_queue.clear();
            std::memset(g_queued_mask, 0, sizeof g_queued_mask);
        }
        cleanup_context_and_modules();
        return;
    }
    // Wake the worker immediately if any early-boot unlock requests queued while setup was running.
    g_cv.notify_one();
}

void set_suspended(bool suspended) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_suspended = suspended;
    }
    if (!suspended) g_cv.notify_one();
}

bool available() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_state == State::Ready || g_state == State::SetupRunning;
}

bool unlock(int32_t trophy_id) {
    if (trophy_id < 0 || trophy_id >= kMaxTrophies) return false;
    bool notify = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_state == State::Disabled || g_stop) return false;
        if (mask_get(g_unlocked_mask, trophy_id) || mask_get(g_queued_mask, trophy_id)) return true;
        mask_set(g_queued_mask, trophy_id);
        g_pending_queue.push_back(trophy_id);
        notify = (g_state == State::Ready && !g_suspended);
    }
    if (notify) g_cv.notify_one();
    return true;
}

void shutdown() {
    g_stopping.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_stop = true;
        g_state = State::Disabled;
        g_pending_queue.clear();
        std::memset(g_queued_mask, 0, sizeof g_queued_mask);
    }
    g_cv.notify_all();

    {
        std::lock_guard<std::mutex> hlk(g_handle_mu);
        const SceNpTrophyHandle h = g_active_handle.load(std::memory_order_acquire);
        if (h != abi::kInvalidHandle) sceNpTrophyAbortHandle(h);
    }

    g_worker.join();

    if (g_setup_running.exchange(false, std::memory_order_acq_rel)) {
        if (sceNpTrophySetupDialogGetStatus() == SCE_COMMON_DIALOG_STATUS_RUNNING)
            sceNpTrophySetupDialogAbort();
        sceNpTrophySetupDialogTerm();
    }

    cleanup_context_and_modules();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        std::memset(g_unlocked_mask, 0, sizeof g_unlocked_mask);
        g_stop = false;
        g_suspended = false;
    }
    g_stopping.store(false, std::memory_order_release);
}

}  // namespace radical::trophy

#endif  // __vita__
