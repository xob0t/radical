Checks Timeline handoff to a continuously-enabled AnimatorController (`WriteDefaultValues=true`
states omitting Timeline-animated transform and sprite properties, for both
`keepAnimatorStateOnDisable = false` and `true`) and surgical mid-playback
`SetGenericBinding`/`ClearGenericBinding` on one track while sibling `AnimationTrack` and
`ActivationTrack` (`Revert`) keep playing.

- `stop-stay-wd`: Timeline (`wrap=None`) finishes over an enabled Animator in an empty WD state,
  transitions to another WD state animating an unrelated child, back to empty WD, then calls `Rebind()`.
- `stop-from-idle`: Enabled Animator plays `Idle`, Timeline takes over, `Stop()` hands back as the
  controller transitions to `DeadOther` (`WD=true`, omitting `Art` transform and sprite), then
  script transitions back to `Idle`.
- `unbind-stay-wd`: Same as `stop-stay-wd`, detaching via `SetGenericBinding(track, null)` instead
  of stopping the director.
- `keep-rebind`: `keepAnimatorStateOnDisable = true` detaching via `SetGenericBinding(track, null)`
  while enabled preserves original controller defaults (`art = 0`, `spr = idle`).
- `stop-keep-same-frame`: `keepAnimatorStateOnDisable = true` with `Stop()` + `enabled = false` on
  the same frame, then `enabled = true` + `Rebind()` restores original controller defaults.
- `surgical`: Mid-playback `SetGenericBinding(trackA, null)`, rebind, and `ClearGenericBinding`
  while sibling `trackB` enters a clip gap and an `ActivationTrack` (`Revert`) stays active until
  `Stop()`.
