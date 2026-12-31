Creates a DontDestroyOnLoad persistent object, additively loads a stage scene asynchronously,
activates an inactive scene root, moves a runtime object into the stage scene, unloads the
scene asynchronously, verifies stale UnityEngine.Object references become fake-null while the
persistent carrier survives, and completes Resources.UnloadUnusedAssets.
