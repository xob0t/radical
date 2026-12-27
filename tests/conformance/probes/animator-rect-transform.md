# animator-rect-transform

Tests how Unity's `Animator` binds and evaluates `RectTransform` (`m_AnchoredPosition.{x,y}`, `m_LocalPosition.{x,y,z}`) vs `Transform` (`m_LocalPosition.{x,y,z}`) curves on child `RectTransform` GameObjects, including clips that record both `RectTransform.m_AnchoredPosition.{x,y}` and `RectTransform.m_LocalPosition.{x,y,z}`.
