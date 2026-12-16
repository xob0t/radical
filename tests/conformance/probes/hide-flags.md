Two runtime meshes have no references from the scene or static fields. Only the one with
`HideAndDontSave` survives `Resources.UnloadUnusedAssets`. Clearing just `DontUnloadUnusedAsset`
lets the next sweep release it. The probe waits for each operation to finish before checking.
