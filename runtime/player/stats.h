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
#pragma once

namespace radical::player::stats {

// Called once per frame after its work is done (before pacing), with the frame's work seconds.
void frame_end(int frame, double work_seconds);
// Seconds of the current frame spent on test tooling (RADICAL_RENDER_SHOT's read-back and PNG
// encoding): left out of the frame's work.
void exclude(double seconds);
// The whole-run summary.
void run_end();

}  // namespace radical::player::stats
