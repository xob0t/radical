`OnTransformChildrenChanged` delivery and ordering across hierarchy mutations (`SetParent`, `Instantiate` with a parent,
sibling-order setters, `DetachChildren`, `Destroy`, `DestroyImmediate`, and scene unload), active/enabled receiver
filtering, and live `RectTransform` layout rebuilds driven by `OnTransformChildrenChanged`. `default`: direct-parent
scoping, exact ordering against `OnTransformParentChanged` and clone/destroy lifecycle callbacks, `childCount` and child
order observed inside callbacks, no-op filtering, and a `Canvas.willRenderCanvases` horizontal layout rebuild on live
add, remove, and reorder. `state`: disabled `MonoBehaviour` on an active parent, inactive parents (previously awakened
and never awakened), active/inactive `SetParent` transitions (including inactive/never-awakened `OnTransformParentChanged`),
and additive scene unload. `edge`: reparenting during `OnDisable` of `Destroy` (both root and surviving descendant),
`DetachChildren` live reorder, append, and single-child one-shot reattach during callbacks, live component-list mutation
(add, self-remove, remove-other) during `OnTransformChildrenChanged`, and `SetParent` into and out of a persistent
prefab asset.
