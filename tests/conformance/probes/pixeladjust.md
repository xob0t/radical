Pixel-perfect screen-space canvases: `RectTransformUtility.PixelAdjustRect` (the rect uGUI's `Graphic` draws on a
pixel-perfect canvas), `PixelAdjustPoint`, and `Canvas.pixelPerfect` on nested canvases (the root's unless
`overridePixelPerfect`). Elements with edges half and a quarter of a pixel off the grid, odd sizes and a scaled child,
on an overlay canvas at scale 0.5
Float values may differ by up to 16 ulps: the adjusted corners come back through the element's inverse transform
(the icon's 1.5 pixels a unit makes thirds), which Unity and Radical round in another order.
