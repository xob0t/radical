// Frame and memory statistics for the log: what a run costs, as input for the Vita budget.
//
// Every 300 frames (the same windows as timing's "time" lines) the log gets:
//   stats frames a-b: work p50 x p99 y max z ms; ...
//       work is the frame's own CPU time, from the frame's start to the end of its audio, before
//       any pacing sleep and without screenshot time; in deterministic mode (RADICAL_FIXED_DT)
//       nothing sleeps, so it is the whole frame
//   stats frames a-b: per frame DrawMesh d (max), DrawMeshNow n, device draws g (max), batches b
//         of q draws, buffer writes w (KiB): what scripts queued, what reached the GPU API, and
//         how many draws merged how many queued items, averaged over the window
//   mem   private P MiB, working set W MiB, GC heap H MiB (used U MiB); live objects by class;
//         texture bytes on the CPU and the device, mesh bytes; the Mesh objects' native heap bytes
//         (the objects and everything they own) with their heap block count and an estimate of
//         what the heap spends on them (core/heap_bytes.h); the object tables' heap bytes; the
//         device buffers alive. A figure the OS or the GC can't give is written "unavailable"
//         (not 0 MiB)
//   stats start-up: frame N ended T ms after the process started (frames 0 and 100)
// and at the end of the run one "stats run" line over every frame after the first 10. Frames
// slower than 50 ms get a "slow frame" line (the first 200) with the GC's used size before and
// after, which shows whether a collection ran in them.
//
// The per-frame record, frames.tsv (set_frames_file; the player puts it beside the icall report):
// one row a frame, written while the run goes (player/frame_record.h: in flushed chunks of 120
// rows, so a crash loses at most the last chunk; at most 1,000,000 rows, and the log says when the
// limit cut it off or a write failed), with a header naming the columns:
//   frame, work_ms                      the frame's work, trim_ms included
//   frame_ms                            the wall time since the previous frame's end: that frame's pacing
//                                       wait (vblank, targetFrameRate), then this frame's work. Frames as
//                                       the player gets them; the Vita's disp_ columns say what the screen
//                                       showed
//   excluded_ms                         test tooling's time in the frame (RADICAL_RENDER_SHOT's read-back
//                                       and encoding), left out of work_ms and frame_ms; the display still
//                                       waited for it, so its repeats aren't the game's (tools/frames.py
//                                       leaves them out)
//   trim_ms                             the texture pack's trim at the frame's end (it may wait for
//                                       the GPU), timed as part of the frame's work
//   draw_mesh, device_draws             DrawMesh calls the scripts made, and the device's draws
//   fixed_steps, instantiated,
//   objects_loaded                      the frame's FixedUpdate steps (more than one: a catch-up), its
//                                       Object.Instantiate calls and the objects it read from the data
//                                       (core/frame_counts.h)
//   tp_resident_mib, tp_in_flight_mib   the texture pack's pages on the device at the frame's end
//   tp_drawn, tp_loads, tp_evictions, tp_waits, tp_load_ms, tp_wait_ms, tp_redirected, tp_from_source
//                                       the frame's pages drawn from, loads, evictions, waits for
//                                       the GPU and their time, and draws that went to a page or
//                                       didn't (render/texture_pack.h, take_frame)
//   tp_main_loads, tp_preload_hits, tp_preload_waits, tp_main_load_ms, tp_preload_wait_ms
//                                       loading ahead: the frame's loads read and checked on the main
//                                       thread, and loads of pages the worker prepared (tp_loads is
//                                       their sum), of those the ones waited for while the worker read
//                                       them, the main thread's load time for the first kind and its
//                                       waits for the worker
//   tp_preload_queued, tp_preloaded, tp_preload_wasted, tp_preload_cancelled, tp_worker_ms,
//   tp_prepared_mib                     pages queued for the worker, read and checked there, prepared
//                                       and dropped undrawn (stale, or budget pressure), cancelled or
//                                       taken over before the worker read them; the worker's time for
//                                       the pages it finished; CPU MiB prepared at the frame's end
//   tp_main_read_ms, tp_main_hash_ms, tp_main_decode_ms, tp_worker_read_ms, tp_worker_hash_ms,
//   tp_worker_decode_ms                 where the page reads' time went, on the main thread (part of
//                                       tp_main_load_ms) and on the worker (tp_worker_ms): reading
//                                       the stored bytes, their SHA-256 and the texel decode
//   tp_main_open_ms, tp_worker_open_ms  zero with format 8, since containers open with the pack
//   tp_worker_gated_ms                  the worker's reads held back while the main thread read (not
//                                       in tp_worker_ms)
//   tp_hints, tp_preload_promoted       groups the game's code named (texture_pack::preload_group),
//                                       and queued pages they moved up (their new pages are in
//                                       tp_preload_queued)
//   au_plays, au_clip_reads, au_opens, au_main_ms, au_start_ms, au_read_ms, au_open_ms, au_file_ms,
//   au_worker_reads, au_worker_opens, au_worker_ms, au_starts, au_start_delay_ms, au_waiting, au_primes,
//   au_out_gaps, au_out_gap_ms, au_mix_max_ms
//                                       audio (audio/audio.h, take_frame): the frame's play calls; the
//                                       clips read and the voices' streams opened on the main thread;
//                                       the main thread's time in audio icalls, of it the engine's start,
//                                       the clip reads and the stream opens, and of those two the file's
//                                       opens and reads; clips read and streams opened on the streamer
//                                       thread and its time on them; voices that started sounding and
//                                       the longest delay among them from their Play (or scheduled time)
//                                       to their first sample; voices waiting for their data at the end;
//                                       clips primed on the loader thread (preloadAudioData); grains the
//                                       output handed over after the device ran dry and the silence that
//                                       made (audio/output.h: the PS Vita's output), and its longest
//                                       mixer call
//   host_ms                             the time taken by the host's columns, after the frame's
//                                       work and not in work_ms (the Vita's include kernel queries)
//   then the host's own columns (set_host_columns; the Vita's heaps and its display flips).
// With a texture pack open, the end of the run also gets a "texture-pack per frame" line: how many
// frames loaded pages, and the loads and load time per frame among them (p50, p99, max).
#pragma once

#include <functional>
#include <string>
#include <vector>

namespace radical::player::stats {

// The texture pack's end-of-frame trim, timed (it may wait for the GPU). The player calls it at the
// end of the frame's work, before it takes the frame's work time.
void trim();
// Called at each frame's start, after its time is set: the per-frame figures (profile::frame_begin)
// start here, then the host's frame-begin function, if any, runs.
void frame_begin(int frame);
// Called once per frame after its work is done (before pacing), with the frame's work seconds.
void frame_end(int frame, double work_seconds);
// Test tooling inside a frame (RADICAL_RENDER_SHOT's read-back and PNG encoding) runs in a
// profile::Excluded scope: left out of the frame's work and of every other per-frame figure.
// The whole-run summary, and frames.tsv.
void run_end();
// Flushes buffered frames.tsv rows to disk immediately (thread-safe; e.g. on platform suspend).
void flush();
// Where frames.tsv goes ("" for nowhere, the default).
void set_frames_file(const std::string& path);
// Enables or disables writing frames.tsv rows (true by default). Disabling skips opening
// frames.tsv, spawning its writer thread, and sampling host per-frame columns while keeping the
// output folder available for opt-in profile/GPU dumps and frame_begin host hooks.
void set_frames_enabled(bool enabled);
bool frames_enabled();
// Columns the host adds to every row of frames.tsv: their names, and a function that appends this
// frame's values in that order, called once a frame.
void set_host_columns(std::vector<std::string> names, std::function<void(std::vector<float>&)> values);
// A function the host runs at each frame's start (frame_begin): the Vita's GC columns take their baseline at frame 0's.
void set_host_frame_begin(std::function<void(int)> begin);

}  // namespace radical::player::stats
