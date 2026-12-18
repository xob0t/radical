Interaction between `ActivationTrack`, `AnimationTrack` (`m_IsActive` curves on children of the bound `Animator`), and child `AnimatorController`s in `PreLateUpdate`, plus sub-frame `m_IsActive` sampling.

- `act-then-anim`: `ActivationTrack` `[0.20, 0.75)` on inactive `Parent` ordered before `AnimationTrack` (infinite clip) holding `EyeOn` (`activeSelf=true`) OFF until `0.50` and `EyeOff` (`activeSelf=false`) ON until `0.50`.
- `anim-then-act`: same with `AnimationTrack` ordered before `ActivationTrack`.
- `act-at-zero`: same with `ActivationTrack` `[0.00, 0.75)`.
- `reverse-deactivate`: `ActivationTrack` turns `Parent` OFF at `0.20` while `AnimationTrack` turns `EyeOff` ON at `0.20`.
- `inactive-no-act`: `AnimationTrack` bound to inactive `Parent` with no `ActivationTrack`; script activates `Parent` at frame 15.
- `manual-eval`: `DirectorUpdateMode.Manual` with `Evaluate()` at `t=0.25` and `t=0.55`.
- `sub-ctrl`: `ActivationTrack` activates inactive `Parent` at `0.20` while `AnimationTrack` holds `Child` OFF until `0.50`. Both earlier-created and later-created child `AnimatorController`s under `Child` must not run on the activation frame (Timeline applies before `AnimatorController`s in `PreLateUpdate`), and defer to the next frame when `AnimationTrack` re-enables `Child`.
- `act-only-ctrl`: control for `sub-ctrl` without `AnimationTrack` hiding `Child`; the child `AnimatorController` runs on the activation frame.
- `pulse-20fps`: 30ms OFF-gap and 30ms ON-pulse stepped over at 20fps (`dt=50ms`), checking Timeline-before-controller order on frame 0 and confirming neither replays skipped `m_IsActive` edges.
- `pulse-50fps`: same clip sampled at 50fps (`dt=20ms`).
