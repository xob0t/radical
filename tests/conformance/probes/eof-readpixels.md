`WaitForEndOfFrame` ordering relative to rendering, presentation, and `Destroy`: `default` checks that
`WaitForEndOfFrame` runs after `Camera.onPostRender` and before the back buffer is presented (so `Texture2D.ReadPixels`
reads the rendered screen, `Graphics.Blit` and `Camera.Render` to the screen are visible to `ReadPixels`, and yielding
another `WaitForEndOfFrame` resumes on the next frame). `destroy` checks `Destroy` and starting a new `WaitForEndOfFrame`
coroutine from inside `WaitForEndOfFrame`.
