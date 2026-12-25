`Canvas`, `CanvasGroup`, and `RectTransformUtility` across `ScreenSpaceOverlay`, `ScreenSpaceCamera` (perspective,
orthographic, sub-viewport, and null camera), and `WorldSpace` canvases. `default`: `Canvas` defaults, `scaleFactor`
and `sortingOrder` ranges, `overrideSorting` lifecycle (reparenting and inactive nested canvas activation), nested
3-level getter inheritance and setter forwarding (`isRootCanvas`, `rootCanvas`, disabled/inactive ancestors and nested
canvases, `targetDisplay` with `Camera.targetDisplay`, root-canvas `scaleFactor` resize `OnRectTransformDimensionsChange`
delivery, `pixelRect`, `renderingDisplaySize`, `renderOrder`, `additionalShaderChannels`, `normalizedSortingGridSize`),
`CanvasGroup` defaults/clamping/`IsRaycastLocationValid`/`CanvasRenderer.GetInheritedAlpha`/`OnCanvasGroupChanged`, and
`RectTransformUtility` (`ScreenPointToLocalPointInRectangle`, `ScreenPointToWorldPointInRectangle`,
`RectangleContainsScreenPoint`, `WorldToScreenPoint`, `FlipLayoutOnAxis`, `FlipLayoutAxes`). `inactive-group-msg`:
tracks `OnCanvasGroupChanged` delivery to inactive child GameObjects (`runtime/player/player.cpp`). `camera-rt-rect`:
tracks `Camera.rect` on `targetTexture`-backed cameras (`runtime/render/renderer.cpp`).
