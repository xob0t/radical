`Canvas`, `CanvasGroup`, and `RectTransformUtility` across `ScreenSpaceOverlay`, `ScreenSpaceCamera` (perspective,
orthographic, sub-viewport, and null camera), and `WorldSpace` canvases. `default`: `Canvas` defaults, `scaleFactor`
and `sortingOrder` ranges, `overrideSorting` lifecycle across reparenting, nested 3-level getter inheritance and setter
forwarding (`isRootCanvas`, `rootCanvas`, disabled/inactive ancestors, `pixelRect`, `renderingDisplaySize`,
`renderOrder`, `additionalShaderChannels`, `normalizedSortingGridSize`), `CanvasGroup` defaults/clamping/
`IsRaycastLocationValid`/`CanvasRenderer.GetInheritedAlpha`/`OnCanvasGroupChanged`, and `RectTransformUtility`
(`ScreenPointToLocalPointInRectangle`, `ScreenPointToWorldPointInRectangle`, `RectangleContainsScreenPoint`,
`WorldToScreenPoint`, `FlipLayoutOnAxis`, `FlipLayoutAxes`). `known-engine-gaps`: tracks out-of-scope engine gaps
(`OnCanvasGroupChanged` on inactive children and `Camera.rect` on `targetTexture`).
