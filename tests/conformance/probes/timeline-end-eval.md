`PlayableDirector.time` bounds and `Evaluate()` semantics at or past `clipEnd` (1 `DiscreteTime` tick past `duration`) and at negative times across `DirectorWrapMode.None`, `Hold`, and `Loop`.

- `none-eval`: `DirectorWrapMode.None` playing director with four `ActivationTrack` clips (`[0.5, 1.0]`: `LeaveAsIs`, `Revert`, `Active`, `Inactive`) and an `AnimationTrack` clip (`[0.5, 1.0]`, `Body.x` 0 -> 2). Sets `time = 1.0` (`clipEnd`) and calls `Evaluate()` on frame 2, then runs subsequent updates.
- `hold-eval`: same with `DirectorWrapMode.Hold`.
- `loop-eval`: same with `DirectorWrapMode.Loop`.
- `stopped-eval`: stopped (`playOnAwake = false`) `None`, `Hold`, and `Loop` directors; sets `time = 1.0` (`clipEnd`) and calls `Evaluate()`.
- `far-past-eval`: playing `None`, `Hold`, and `Loop` directors; sets `time = duration + 5.0` and calls `Evaluate()`.
- `negative-eval`: playing `None`, `Hold`, and `Loop` directors with `[0, 0.5]` and `[0.5, 1.0]` activation tracks and `[0, 1.0]` animation track; sets `time = -1.0` and calls `Evaluate()`.
- `no-eval-next-update`: playing `None`, `Hold`, `Loop` (with activation track) and `None` (animation track only) directors; sets `time = 1.0` (`clipEnd`) without calling `Evaluate()` and lets subsequent `DirectorUpdate` passes run.
- `none-no-act-eval`: `DirectorWrapMode.None` playing director with only an `AnimationTrack` (`[0.5, 1.0]`, no `ActivationTrack`); sets `time = 1.0` (`clipEnd`) and calls `Evaluate()` on frame 2.
- `mid-seek`: `DirectorWrapMode.Hold` playing directors comparing `time = 0.75; Evaluate();` vs `time = 0.75;` without `Evaluate()`.
- `natural-end`: `DirectorWrapMode.None` playing directors with all four `PostPlaybackState` modes comparing natural play-to-end vs explicit `Stop()`.
