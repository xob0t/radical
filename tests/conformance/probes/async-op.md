`AsyncOperation.completed`, a coroutine that yields the operation, and `sceneLoaded`/`sceneUnloaded`, against the
loaded scene's own Awake, OnEnable, Start, first Update, OnDisable and OnDestroy, with markers for the probe's Update,
the coroutine pass after it and LateUpdate. Frames count from the one where the scene woke (`L+n`), went (`U+n`) or was
let through (`A+n`), since a scene operation takes wall-clock time. `load` an additive `LoadSceneAsync` (and a handler
added once it is done), `unload` then `UnloadSceneAsync`, `hold` a load held at 0.9 by `allowSceneActivation`
