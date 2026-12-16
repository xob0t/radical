A second scene reads Time.timeSinceLevelLoad from Awake, OnEnable, activeSceneChanged, sceneLoaded,
Start and its first Update. The initial scene's clock equals Time.time. A Single load resets the clock
between OnEnable and activeSceneChanged even when paused. An additive load preserves it.
