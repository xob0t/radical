`PlayableDirector` lifecycle transitions (`SetActive(false)`/`SetActive(true)`, `enabled = false`/`true`, inactive reparent), `Evaluate()` on a stopped director (`playableGraph.IsValid()` and subsequent `Stop()`/`SetActive(false)`/`Destroy()`), and `ActivationTrack` clip hitch step-over at 20 fps.

- `deactivate-playing`: playing `playOnAwake` director (`initialTime=0.1`, `Hold`) bound to an external controller-driven `Animator` and 4 external `ActivationTrack`s (`LeaveAsIs`, `Revert`, `Active`, `Inactive`), deactivated via `SetActive(false)` on frame 3 and reactivated on frame 7.
- `disable-playing`: same for `director.enabled = false` / `enabled = true` on both a `playOnAwake` director and a non-`playOnAwake` director started via `Play()`.
- `reparent-inactive`: playing `playOnAwake` director reparented under an inactive parent on frame 3 and back under an active parent on frame 7.
- `stopped-evaluate`: stopped directors (`playOnAwake=false`) calling `time = 0.5; Evaluate();` on frame 1 (plus a null-asset director), followed on frame 4 by `Stop()`, `SetActive(false)`, or `Destroy(director)`.
- `activation-hitch-20fps`: 20 fps (`dt=0.05`) `None` directors whose `ActivationTrack` clip `[0.21, 0.24)` is stepped completely over between `t=0.20` and `t=0.25`.
