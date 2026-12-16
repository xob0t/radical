Equal-depth cameras render and appear in `Camera.allCameras` in enable order (`RenderManager::AddCamera`
semantics), not creation or serialized file order.

- `CamA` (created first, initially inactive, depth 0) and `CamB` (created second, initially active, depth 0):
  activating `CamA` places it after `CamB`.
- Disabling and re-enabling `CamB` via `Behaviour.enabled` moves it after `CamA`.
- Deactivating and reactivating `CamA` via `GameObject.SetActive` moves it after `CamB`.
- Reparenting `CamB` under an inactive parent and back moves it after `CamA`.
- Setting `Camera.depth` (even to the same value) re-inserts the camera at the end of its depth bucket, and `Camera.allCameras` is ordered by `(depth, enable_order)`.
- Activating an inactive parent containing two sibling cameras enables them in hierarchy order.
