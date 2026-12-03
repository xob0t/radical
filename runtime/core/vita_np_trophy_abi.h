// Clean-room PS Vita ABI declarations for SceNpTrophy, SceNpManager, and SceNpTrophySetupDialog
// functions exported by VitaSDK's SceNpTrophy_stub_weak, SceNpManager_stub_weak, and
// SceCommonDialog_stub libraries that are not shipped in VitaSDK's public headers.
#pragma once

#ifdef __vita__

#include <psp2/common_dialog.h>
#include <psp2/np/common.h>
#include <psp2/types.h>

extern "C" {

typedef SceInt32 SceNpTrophyContext;
typedef SceInt32 SceNpTrophyHandle;
typedef SceInt32 SceNpTrophyId;

typedef struct SceNpTrophyFlagArray {
    SceUInt32 flagBits[4];
} SceNpTrophyFlagArray;

typedef struct SceNpTrophySetupDialogParam {
    SceUInt32 sdkVersion;
    SceCommonDialogParam commonParam;
    SceNpTrophyContext context;
    SceUInt32 options;
    SceUInt8 reserved[128];
} SceNpTrophySetupDialogParam;

typedef struct SceNpTrophySetupDialogResult {
    SceInt32 result;
    SceUInt8 reserved[128];
} SceNpTrophySetupDialogResult;

// SceNpManager (SceNpManager_stub_weak)
int sceNpInit(const SceNpCommunicationConfig* config, SceNpOptParam* opt);
void sceNpTerm(void);

// SceNpTrophy (SceNpTrophy_stub_weak)
SceInt32 sceNpTrophyInit(void* opt);
SceInt32 sceNpTrophyTerm(void);
SceInt32 sceNpTrophyCreateContext(SceNpTrophyContext* context, const SceNpCommunicationId* commId,
                                  const SceNpCommunicationSignature* commSign, SceUInt64 options);
SceInt32 sceNpTrophyDestroyContext(SceNpTrophyContext context);
SceInt32 sceNpTrophyCreateHandle(SceNpTrophyHandle* handle);
SceInt32 sceNpTrophyDestroyHandle(SceNpTrophyHandle handle);
SceInt32 sceNpTrophyAbortHandle(SceNpTrophyHandle handle);
SceInt32 sceNpTrophyGetTrophyUnlockState(SceNpTrophyContext context, SceNpTrophyHandle handle,
                                         SceNpTrophyFlagArray* flags, SceSize* count);
SceInt32 sceNpTrophyUnlockTrophy(SceNpTrophyContext context, SceNpTrophyHandle handle, SceNpTrophyId trophyId,
                                 SceNpTrophyId* platinumId);

// SceNpTrophySetupDialog (SceCommonDialog_stub)
SceInt32 sceNpTrophySetupDialogInit(const SceNpTrophySetupDialogParam* param);
SceCommonDialogStatus sceNpTrophySetupDialogGetStatus(void);
SceInt32 sceNpTrophySetupDialogGetResult(SceNpTrophySetupDialogResult* result);
SceInt32 sceNpTrophySetupDialogAbort(void);
SceInt32 sceNpTrophySetupDialogTerm(void);

}  // extern "C"

// Public Sony NP / NP Trophy error codes (SCE_NP_*, SCE_NP_TROPHY_*).
// SCE_COMMON_DIALOG_ERROR_NOT_CONFIGURED (0x80020407) is already provided by <psp2/common_dialog.h>.
inline constexpr SceInt32 SCE_NP_ERROR_ALREADY_INITIALIZED = static_cast<SceInt32>(0x80550001u);
inline constexpr SceInt32 SCE_NP_MANAGER_ERROR_ALREADY_INITIALIZED = static_cast<SceInt32>(0x80550501u);
inline constexpr SceInt32 SCE_NP_TROPHY_ERROR_ALREADY_INITIALIZED = static_cast<SceInt32>(0x80551602u);
inline constexpr SceInt32 SCE_NP_TROPHY_ERROR_COMM_SIGN_VERIFY_FAILED = static_cast<SceInt32>(0x8055160Cu);
inline constexpr SceInt32 SCE_NP_TROPHY_ERROR_TROPHY_ALREADY_UNLOCKED = static_cast<SceInt32>(0x8055160Fu);
inline constexpr SceInt32 SCE_NP_TROPHY_ERROR_PLATINUM_CANNOT_UNLOCK = static_cast<SceInt32>(0x80551610u);
inline constexpr SceInt32 SCE_NP_TROPHY_ERROR_TRP_VERIFY_FAILED = static_cast<SceInt32>(0x80551617u);

namespace radical::trophy::abi {

inline constexpr SceNpTrophyContext kInvalidContext = -1;
inline constexpr SceNpTrophyHandle kInvalidHandle = -1;
inline constexpr SceNpTrophyId kInvalidTrophyId = -1;

inline constexpr SceInt32 kNpErrorAlreadyInitialized = SCE_NP_ERROR_ALREADY_INITIALIZED;
inline constexpr SceInt32 kNpManagerErrorAlreadyInitialized = SCE_NP_MANAGER_ERROR_ALREADY_INITIALIZED;
inline constexpr SceInt32 kTrophyErrorAlreadyInitialized = SCE_NP_TROPHY_ERROR_ALREADY_INITIALIZED;
inline constexpr SceInt32 kTrophyErrorCommSignVerifyFailed = SCE_NP_TROPHY_ERROR_COMM_SIGN_VERIFY_FAILED;
inline constexpr SceInt32 kTrophyErrorTrophyAlreadyUnlocked = SCE_NP_TROPHY_ERROR_TROPHY_ALREADY_UNLOCKED;
inline constexpr SceInt32 kTrophyErrorPlatinumCannotUnlock = SCE_NP_TROPHY_ERROR_PLATINUM_CANNOT_UNLOCK;
inline constexpr SceInt32 kTrophyErrorTrpVerifyFailed = SCE_NP_TROPHY_ERROR_TRP_VERIFY_FAILED;

// Verify struct ABI sizes against PS Vita 32-bit ARM EABI layout.
static_assert(sizeof(SceNpCommunicationId) == 0x0C, "SceNpCommunicationId size mismatch");
static_assert(sizeof(SceNpCommunicationSignature) == 0xA0, "SceNpCommunicationSignature size mismatch");
static_assert(sizeof(SceNpTrophyFlagArray) == 0x10, "SceNpTrophyFlagArray size mismatch");
static_assert(sizeof(SceNpTrophySetupDialogParam) == 0xD8, "SceNpTrophySetupDialogParam size mismatch");
static_assert(sizeof(SceNpTrophySetupDialogResult) == 0x84, "SceNpTrophySetupDialogResult size mismatch");
static_assert(static_cast<SceUInt32>(SCE_COMMON_DIALOG_ERROR_NOT_CONFIGURED) == 0x80020407u,
              "SCE_COMMON_DIALOG_ERROR_NOT_CONFIGURED mismatch");

}  // namespace radical::trophy::abi

#endif  // __vita__
