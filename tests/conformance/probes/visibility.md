`Renderer.isVisible` and `OnBecameVisible`/`OnBecameInvisible`, with each line's frame and phase (Awake, Start,
FixedUpdate, Update, LateUpdate, a camera's onPreCull, onPreRender or onPostRender, end of frame). `default`: one
camera; in and out of view from the start, moved out (in Update and in LateUpdate) and back, a renderer disabled and
enabled, one starting disabled, a GameObject deactivated and activated, one made in Update. `destroy`: a visible
renderer's GameObject destroyed, and a renderer destroyed alone. `cameras`: two cameras and culling masks, a camera
disabled, a mask cleared, a RenderTexture camera. `coroutine`: the messages returning IEnumerator. `mutate`: one handler
tints its renderer and disables another that entered in the same cull. `render`: a disabled camera drawn with
`Camera.Render` from Update. `reenable`: a renderer disabled and enabled between two cameras. `animation`: an
AnimationClip's `m_Enabled`. `reader`: `isVisible` with no handler anywhere. `willrender`: `OnWillRenderObject` per
camera. `willrender-mutate` covers a disabled watcher, a masked renderer, tinting before a draw, self-disable
and destruction from the callback.
