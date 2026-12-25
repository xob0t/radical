`RectTransform` geometry, setters, multi-level parent resize propagation, and helper methods. Covers defaults (null and
plain `Transform` parents), point/horizontal-stretch/vertical-stretch/full-stretch/partial-stretch/inverted anchors,
negative `sizeDelta`, `pivot` / `localPosition` / `anchoredPosition` / `anchoredPosition3D` / `offsetMin` / `offsetMax`
interactions, 3-level nested parent resize propagation, `SetInsetAndSizeFromParentEdge` (all four edges with default
and asymmetric pivots), `SetSizeWithCurrentAnchors`, `GetLocalCorners` and `GetWorldCorners` (rotation, non-uniform
scale, negative scale, nested parent), and `ForceUpdateRectTransforms`.
