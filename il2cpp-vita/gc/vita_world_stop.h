/* Radical: thread-owned GC stop-the-world state for the PS Vita (gc/vita_platform.inc).
 * Pure C header with no Vita dependencies so it can be unit-tested on PC
 * (tests/vita-il2cpp/device_path_test.cpp).
 *
 * Stores the collecting thread's SceUID while the world is stopped and -1 when idle.
 * Set after radical_stop_all() succeeds and cleared BEFORE radical_resume_all(), so
 * native threads (log, preload, audio) and resumed mutators never bypass locks in
 * os/Vita/FilePaths.cpp — only the collecting thread itself (e.g. a GC profiler callback)
 * takes the try_lock fallback. */
#ifndef RADICAL_VITA_WORLD_STOP_H
#define RADICAL_VITA_WORLD_STOP_H

typedef struct RadicalWorldStop {
    volatile int stopper_uid;
} RadicalWorldStop;

#define RADICAL_WORLD_STOP_INIT { -1 }

static inline void radical_world_stop_enter(RadicalWorldStop *ws, int self_uid)
{
    __atomic_store_n(&ws->stopper_uid, self_uid, __ATOMIC_RELEASE);
}

static inline void radical_world_stop_leave(RadicalWorldStop *ws)
{
    __atomic_store_n(&ws->stopper_uid, -1, __ATOMIC_RELEASE);
}

/* One atomic load on the idle path; invokes get_tid() only while a stop is active. */
static inline int radical_world_stop_is_stopper(const RadicalWorldStop *ws, int (*get_tid)(void))
{
    int stopper = __atomic_load_n(&ws->stopper_uid, __ATOMIC_ACQUIRE);
    return stopper >= 0 && stopper == get_tid();
}

#endif
