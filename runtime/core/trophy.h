// Native platform trophy support (SceNpTrophy on PS Vita, deduped stub on PC).
//
// Thread-safe: `unlock()` may be called from any thread (including managed threads via
// Radical.Trophy::Unlock). On the PS Vita, all blocking SceNpTrophy IPC calls run on a
// dedicated native engine thread (core/native_thread.h, outside the garbage collector).
#pragma once

#include <cstdint>

namespace radical::trophy {

// Initializes trophy support for `np_comm_id` (format: 9 uppercase alphanumerics + "_" + 2 digits,
// e.g. "ABCD00001_00"; NPWR* IDs are refused). Passing nullptr or an empty string is a safe no-op.
// On PS Vita, stays cleanly disabled if app0:sce_sys/trophy/<np_comm_id>/TROPHY.TRP is absent or
// RADICAL_TROPHIES=0 is set.
void init(const char* np_comm_id);

// Aborts any in-flight trophy operation, stops the worker thread, closes any active setup dialog,
// destroys the trophy context, and unloads any sysmodules loaded by init(). Safe to call multiple times.
void shutdown();

// True while the SceNpTrophySetupDialog is running and needs per-frame sceCommonDialogUpdate() calls.
bool is_setup_running();

// Polls the trophy setup dialog once per frame after sceCommonDialogUpdate() while is_setup_running().
void poll_setup();

// Pauses (true) or resumes (false) background trophy IPC when the Vita app suspends or resumes.
void set_suspended(bool suspended);

// True iff trophy support is initialized and active on PS Vita, or RADICAL_TROPHIES_TEST=1 on PC.
bool available();

// Requests unlocking trophy `trophy_id` (0..127). Thread-safe and deduplicated.
// Returns true if accepted or already unlocked while active/pending; false if disabled or out of range.
bool unlock(int32_t trophy_id);

}  // namespace radical::trophy
