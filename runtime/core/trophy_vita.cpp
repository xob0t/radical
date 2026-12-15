// Clean-room PS Vita native trophy runtime (SceNpTrophy + SceNpTrophySetupDialog).
// See runtime/core/trophy.h for the contract.
#ifdef __vita__

#include "core/trophy.h"

#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr.h>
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
#include "core/platform.h"
#include "core/vita_np_trophy_abi.h"
#include "core/mutex.h"
#include "core/cond_var.h"

namespace radical::trophy {

namespace {

constexpr int32_t kMaxTrophies = 128;

// How long the setup dialog may stay open after polling starts before it is aborted. Measured from the first
// poll_setup() call (once sceCommonDialogUpdate() begins pumping the dialog after frame 0 renders), so long cold scene
// loads before frame 0 do not trip the watchdog prematurely. A good pack registers in 2-12 s on a console (the first
// time longest); a rejected one (or a console without NoTrpDrm) leaves a system error popup (e.g. NP-8435-0) up,
// waiting for an OK that no unattended run presses.
constexpr double kDefaultSetupTimeout = 15.0;
// After sceNpTrophySetupDialogAbort(), how long to wait for FINISHED before giving the set up for this session.
constexpr double kAbortGrace = 5.0;

enum class State : uint8_t {
    Disabled = 0,
    SetupRunning = 1,
    Ready = 2,
};

platform::Mutex g_mu;
platform::CondVar g_cv;
platform::Mutex g_handle_mu;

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
bool g_inited_trophy = false;

// Setup dialog watchdog (main thread only: init() and poll_setup()).
constexpr double kAbortRetryInterval = 1.0;
constexpr double kShutdownAbortWait = 1.0;
double g_setup_started = 0.0;
double g_setup_first_poll = 0.0;
double g_setup_timeout = kDefaultSetupTimeout;
double g_abort_started = 0.0;
double g_abort_last_try = 0.0;
double g_term_last_try = 0.0;
bool g_setup_aborted = false;
bool g_abort_accepted = false;
bool g_setup_abandoned = false;
bool g_setup_term_pending = false;  // setup failed/aborted and Term() failed; cleanup-only retries until shutdown

platform::NativeThread g_worker;

// RADICAL_TROPHY_SETUP_TIMEOUT: seconds the setup dialog may stay open (0 waits forever).
double setup_timeout_seconds() {
    const char* env = std::getenv("RADICAL_TROPHY_SETUP_TIMEOUT");
    if (!env || !*env) return kDefaultSetupTimeout;
    char* end = nullptr;
    const double v = std::strtod(env, &end);
    if (end == env || *end != '\0' || !(v >= 0.0) || v > 86400.0) {
        RWARN("trophy", "RADICAL_TROPHY_SETUP_TIMEOUT='%s' is not a number of seconds (0..86400); using %.0f s", env,
              kDefaultSetupTimeout);
        return kDefaultSetupTimeout;
    }
    return v;
}

void disable_after_setup() {
    std::lock_guard<platform::Mutex> lk(g_mu);
    g_state = State::Disabled;
    g_pending_queue.clear();
    std::memset(g_queued_mask, 0, sizeof g_queued_mask);
}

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
        std::lock_guard<platform::Mutex> hlk(g_handle_mu);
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
    std::lock_guard<platform::Mutex> hlk(g_handle_mu);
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
                    std::lock_guard<platform::Mutex> lk(g_mu);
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
            std::unique_lock<platform::Mutex> lk(g_mu);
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
            std::lock_guard<platform::Mutex> lk(g_mu);
            mask_clear(g_queued_mask, id);
            if (g_stop) break;
            continue;
        }

        SceNpTrophyId plat_id = abi::kInvalidTrophyId;
        const SceInt32 r = sceNpTrophyUnlockTrophy(g_ctx, h, id, &plat_id);
        release_handle(h);

        {
            std::lock_guard<platform::Mutex> lk(g_mu);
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
        std::lock_guard<platform::Mutex> lk(g_mu);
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

    // No sceNpInit: SceNpTrophy doesn't need the NP manager. On a real console (2026-12-03) an NP manager
    // started with sceNpInit(nullptr, nullptr) and no network set up pinned one CPU core at 100% from about 25 s
    // after start, and the game's frames stalled for seconds each (app 0 fps) until sceNpTerm. Same build, same
    // installed set, only sceNpInit skipped: 900 smooth frames and the set still ready.
    SceInt32 r = sceNpTrophyInit(nullptr);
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
        std::lock_guard<platform::Mutex> lk(g_mu);
        g_stop = false;
        g_suspended = false;
        std::memset(g_unlocked_mask, 0, sizeof g_unlocked_mask);
        std::memset(g_queued_mask, 0, sizeof g_queued_mask);
        g_pending_queue.clear();
        g_state = State::SetupRunning;
    }
    g_setup_timeout = setup_timeout_seconds();
    g_setup_started = platform::now();
    g_setup_first_poll = 0.0;
    g_abort_started = 0.0;
    g_abort_last_try = 0.0;
    g_term_last_try = 0.0;
    g_setup_aborted = false;
    g_abort_accepted = false;
    g_setup_abandoned = false;
    g_setup_term_pending = false;
    g_stopping.store(false, std::memory_order_release);
    g_setup_running.store(true, std::memory_order_release);
    if (g_setup_timeout > 0.0)
        RLOG("trophy", "setup dialog started for %s (aborted if still open after %.0f s)", np_comm_id, g_setup_timeout);
    else
        RLOG("trophy", "setup dialog started for %s (no timeout)", np_comm_id);
}

bool is_setup_running() {
    return g_setup_running.load(std::memory_order_acquire);
}

void poll_setup() {
    if (!g_setup_running.load(std::memory_order_acquire)) return;

    // Cleanup-only state: setup already failed or finished with a failed Term(); never re-read
    // the result or re-enable trophies, only retry Term() at a bounded interval until it succeeds.
    if (g_setup_term_pending) {
        const double now = platform::now();
        if (now - g_term_last_try < kAbortRetryInterval) return;
        g_term_last_try = now;
        const SceInt32 tr = sceNpTrophySetupDialogTerm();
        const SceCommonDialogStatus after = sceNpTrophySetupDialogGetStatus();
        if (tr >= 0 || after == SCE_COMMON_DIALOG_STATUS_NONE) {
            g_setup_term_pending = false;
            g_setup_running.store(false, std::memory_order_release);
            cleanup_context_and_modules();
        }
        return;
    }

    const SceCommonDialogStatus status = sceNpTrophySetupDialogGetStatus();
    if (status != SCE_COMMON_DIALOG_STATUS_FINISHED) {
        // Watchdog: the system's dialog may sit on an error popup (e.g. NP-8435-0) waiting for an OK nobody presses.
        const double now = platform::now();
        const double open_for = now - g_setup_started;
        if (status != SCE_COMMON_DIALOG_STATUS_RUNNING) {
            // Neither running nor finished: nothing will ever finish it. Give it up now.
            RWARN("trophy", "trophy setup dialog is in status %d (not running) after %.1f s; trophies disabled",
                  int(status), open_for);
            const SceInt32 tr = sceNpTrophySetupDialogTerm();
            const SceCommonDialogStatus after = sceNpTrophySetupDialogGetStatus();
            disable_after_setup();
            if (tr >= 0 || after == SCE_COMMON_DIALOG_STATUS_NONE) {
                g_setup_running.store(false, std::memory_order_release);
                cleanup_context_and_modules();
            } else {
                g_setup_term_pending = true;
                g_term_last_try = now;
                RWARN("trophy",
                      "trophy setup dialog Term failed (0x%08X, status=%d); deferring cleanup with bounded retries",
                      unsigned(tr), int(after));
            }
            return;
        }
        if (g_setup_first_poll == 0.0) g_setup_first_poll = now;
        const double polled_for = now - g_setup_first_poll;
        if (!g_setup_aborted && g_setup_timeout > 0.0 && polled_for >= g_setup_timeout) {
            const SceInt32 ar = sceNpTrophySetupDialogAbort();
            g_setup_aborted = true;
            g_abort_accepted = (ar >= 0);
            g_abort_started = now;
            g_abort_last_try = now;
            disable_after_setup();  // unlock() stops queueing right away; the dialog closes over the next frames
            RWARN("trophy",
                  "trophy setup dialog still open after %.1f s of polling (%.1f s since init): the system is most "
                  "likely showing an error popup (e.g. NP-8435-0 for a TROPHY.TRP it rejects, or a signature error "
                  "without the NoTrpDrm taiHEN plugin under *main in ur0:tai/config.txt); aborting it "
                  "(sceNpTrophySetupDialogAbort = 0x%08X), trophies disabled for this session "
                  "(RADICAL_TROPHY_SETUP_TIMEOUT sets the wait, 0 waits forever)",
                  polled_for, open_for, unsigned(ar));
        } else if (g_setup_aborted && !g_abort_accepted && now - g_abort_started < kAbortGrace &&
                   now - g_abort_last_try >= kAbortRetryInterval) {
            // Previous Abort() returned an error: retry periodically while within the grace window.
            g_abort_last_try = now;
            const SceInt32 ar = sceNpTrophySetupDialogAbort();
            if (ar >= 0) {
                g_abort_accepted = true;
                RWARN("trophy", "trophy setup dialog abort retry succeeded after %.1f s", now - g_abort_started);
            } else {
                RWARN("trophy", "trophy setup dialog abort retry failed (0x%08X)", unsigned(ar));
            }
        } else if (g_setup_aborted && !g_setup_abandoned && now - g_abort_started >= kAbortGrace) {
            // Still RUNNING past grace period: attempt Term() only if it succeeds; otherwise keep
            // pumping sceCommonDialogUpdate so the OS dialog does not freeze on screen, and record
            // the abandonment so shutdown handles the stuck dialog safely.
            g_setup_abandoned = true;
            if (!g_abort_accepted) {
                const SceInt32 ar = sceNpTrophySetupDialogAbort();
                if (ar >= 0) g_abort_accepted = true;
            }
            const SceInt32 tr = sceNpTrophySetupDialogTerm();
            const SceCommonDialogStatus after = sceNpTrophySetupDialogGetStatus();
            if (tr >= 0 || after == SCE_COMMON_DIALOG_STATUS_NONE) {
                RWARN("trophy", "trophy setup dialog terminated after %.1f s grace window; trophies disabled",
                      kAbortGrace);
                g_setup_running.store(false, std::memory_order_release);
                cleanup_context_and_modules();
            } else {
                g_setup_term_pending = true;
                g_term_last_try = now;
                RWARN("trophy",
                      "trophy setup dialog still active %.1f s after abort (accepted=%d, term=0x%08X, status=%d); "
                      "entering cleanup-only retries",
                      kAbortGrace, g_abort_accepted ? 1 : 0, unsigned(tr), int(after));
            }
        }
        return;
    }

    SceNpTrophySetupDialogResult res{};
    const SceInt32 gr = sceNpTrophySetupDialogGetResult(&res);
    const SceInt32 tr = sceNpTrophySetupDialogTerm();
    const SceCommonDialogStatus after = sceNpTrophySetupDialogGetStatus();
    const bool dialog_terminated = (tr >= 0 || after == SCE_COMMON_DIALOG_STATUS_NONE);
    if (dialog_terminated) g_setup_running.store(false, std::memory_order_release);
    const double now = platform::now();
    const double open_for = now - g_setup_started;

    if (!dialog_terminated || g_setup_aborted || gr < 0 || res.result != SCE_COMMON_DIALOG_RESULT_OK) {
        const SceInt32 err = gr < 0 ? gr : res.result;
        if (!dialog_terminated) {
            g_setup_term_pending = true;
            g_term_last_try = now;
            RWARN("trophy",
                  "trophy setup dialog Term failed after %.1f s (term=0x%08X, status=%d); "
                  "trophies disabled, deferring cleanup with bounded retries",
                  open_for, unsigned(tr), int(after));
        } else if (g_setup_aborted) {
            RWARN("trophy", "trophy setup dialog closed %.1f s after the timeout's abort (getResult=0x%08X, "
                  "result=0x%08X); trophies disabled", now - g_abort_started, unsigned(gr), unsigned(res.result));
        } else if (is_verify_error(err)) {
            RWARN("trophy",
                  "trophy setup dialog failed: 0x%08X (signature/TRP verification failed; install the NoTrpDrm taiHEN "
                  "plugin under *main in ur0:tai/config.txt for homebrew trophies); trophies disabled",
                  unsigned(err));
        } else {
            RWARN("trophy", "trophy setup dialog did not succeed after %.1f s (getResult=0x%08X, result=0x%08X); "
                  "trophies disabled", open_for, unsigned(gr), unsigned(res.result));
        }
        disable_after_setup();
        if (dialog_terminated) cleanup_context_and_modules();
        return;
    }
    RLOG("trophy", "setup dialog finished in %.1f s", open_for);

    {
        std::lock_guard<platform::Mutex> lk(g_mu);
        g_state = State::Ready;
    }

    if (!g_worker.start("radical_trophy", worker_loop, 128 * 1024, platform::NativeThread::Priority::Low)) {
        RERROR("trophy", "failed to start native trophy worker thread; trophies disabled");
        disable_after_setup();
        cleanup_context_and_modules();
        return;
    }
    // Wake the worker immediately if any early-boot unlock requests queued while setup was running.
    g_cv.notify_one();
}

void set_suspended(bool suspended) {
    {
        std::lock_guard<platform::Mutex> lk(g_mu);
        g_suspended = suspended;
    }
    if (!suspended) g_cv.notify_one();
}

bool available() {
    std::lock_guard<platform::Mutex> lk(g_mu);
    return g_state == State::Ready || g_state == State::SetupRunning;
}

bool unlock(int32_t trophy_id) {
    if (trophy_id < 0 || trophy_id >= kMaxTrophies) return false;
    bool notify = false;
    {
        std::lock_guard<platform::Mutex> lk(g_mu);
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
        std::lock_guard<platform::Mutex> lk(g_mu);
        g_stop = true;
        g_state = State::Disabled;
        g_pending_queue.clear();
        std::memset(g_queued_mask, 0, sizeof g_queued_mask);
    }
    g_cv.notify_all();

    {
        std::lock_guard<platform::Mutex> hlk(g_handle_mu);
        const SceNpTrophyHandle h = g_active_handle.load(std::memory_order_acquire);
        if (h != abi::kInvalidHandle) sceNpTrophyAbortHandle(h);
    }

    g_worker.join();

    bool dialog_still_active = false;
    if (g_setup_running.load(std::memory_order_acquire)) {
        if (sceNpTrophySetupDialogGetStatus() == SCE_COMMON_DIALOG_STATUS_RUNNING) {
            const SceInt32 ar = sceNpTrophySetupDialogAbort();
            if (ar < 0) RWARN("trophy", "shutdown: sceNpTrophySetupDialogAbort returned 0x%08X", unsigned(ar));
            const double deadline = platform::now() + kShutdownAbortWait;
            while (sceNpTrophySetupDialogGetStatus() == SCE_COMMON_DIALOG_STATUS_RUNNING &&
                   platform::now() < deadline) {
                sceKernelDelayThread(16 * 1000);
            }
        }
        const SceInt32 tr = sceNpTrophySetupDialogTerm();
        const SceCommonDialogStatus st = sceNpTrophySetupDialogGetStatus();
        if (tr >= 0 || st == SCE_COMMON_DIALOG_STATUS_NONE) {
            g_setup_running.store(false, std::memory_order_release);
        } else {
            RWARN("trophy",
                  "shutdown: trophy setup dialog did not terminate (term=0x%08X, status=%d); "
                  "keeping context alive to avoid freeing a live dialog context",
                  unsigned(tr), int(st));
            dialog_still_active = true;
        }
    }

    if (!dialog_still_active) cleanup_context_and_modules();
    {
        std::lock_guard<platform::Mutex> lk(g_mu);
        std::memset(g_unlocked_mask, 0, sizeof g_unlocked_mask);
        g_stop = false;
        g_suspended = false;
    }
    g_stopping.store(false, std::memory_order_release);
}

}  // namespace radical::trophy

#endif  // __vita__
