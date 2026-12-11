When `Object.Destroy` takes effect, with each pass of the frames around it marked (Update, each FixedUpdate step, a
yield-null coroutine, LateUpdate, end of frame) and the target's own messages, OnDisable and OnDestroy: called from
`update`, `late`, `coroutine`, `fixed` (the first of two steps), `start` (the frame-start pass that starts the target
too), `load` (a loaded scene's Awake, in the next frame's scene-load pass) and `timed` (`Destroy(t, 0.03)` at 50 fps) and `component` (the script alone, from Update). The target has a child with the same logger, and each Destroy call logs the target's active state and its scripts' `enabled` right after
