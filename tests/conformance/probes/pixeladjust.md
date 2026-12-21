Pixel-perfect screen-space canvases: `RectTransformUtility.PixelAdjustRect` (the rect uGUI's `Graphic` draws on a
pixel-perfect canvas), `PixelAdjustPoint`, and `Canvas.pixelPerfect` on nested canvases (the root's unless
`overridePixelPerfect`).

`pixeladjust` checks elements with edges half and a quarter of a pixel off the grid, odd sizes and a scaled child, on an
overlay canvas at scale 0.5. `pixeladjust-edge` checks zero-scale axes (self and ancestor), tiny and negative scales,
rotated elements and ancestors, scale factors 0.5 and 1.5, `pixelPerfect = false`, nested `overridePixelPerfect`,
world-space and null canvases, and zero/sub-pixel/negative rect sizes. `pixeladjust-move` checks that moving, rotating
or scaling a transform under a pixel-perfect screen-space canvas delivers `OnRectTransformDimensionsChange` to each
affected `CanvasRenderer`'s `GameObject` in pre-order (including after a `(0,0,0) -> (1,1,1)` scale transition or
same-frame round-trip), and skips non-pixel-perfect, overridden-off, and world-space canvases.

Float values in `pixeladjust` (up to 16 ulps) and `pixeladjust-edge` (up to 32 ulps) may differ in their lowest bits:
the adjusted edges come back through the element's inverse transform (1.5 pixels a unit makes thirds and nested
rotations compose matrices), which Unity and Radical round in another order.
