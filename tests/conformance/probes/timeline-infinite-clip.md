`AnimationTrack` recorded infinite clip (`m_InfiniteClip`) duration and mode selection (`AnimationTrack.GetSequenceTime` and `TimeUtility.GetAnimationClipLength`).

- `float-round-up`: `BasedOnClips` + `DirectorWrapMode.None` timeline with an infinite `AnimationTrack` (`55 / 60` s at 60 fps, where `float32` rounds up past `55.0 / 60.0`) paired with an `ActivationTrack` (`LeaveAsIs`) ending at exact `55.0 / 60.0`; verifies `duration` uses `Mathf.Round(length * frameRate) / frameRate` (also checked for `2186 / 60` at 60 fps and `29 / 24` at 24 fps) so the `LeaveAsIs` target stays active after natural end.
- `empty`: empty `m_InfiniteClip` (`m_StopTime = 1.0`, no curves or events) paired with a `0.5` s `ActivationTrack` (`LeaveAsIs`); verifies the empty infinite clip contributes `0` duration.
- `time-offset`: `0.5` s `m_InfiniteClip` with non-zero `m_InfiniteClipTimeOffset = 0.3`; verifies Unity's runtime duration and pose evaluation with `m_InfiniteClipTimeOffset`.
- `in-clip-mode`: `AnimationTrack` with `m_Clips.Count == 1` (`0.4` s clip whose `AnimationPlayableAsset.clip` is null) and a non-empty `1.0` s `m_InfiniteClip`; verifies `inClipMode` ignores `m_InfiniteClip`.
