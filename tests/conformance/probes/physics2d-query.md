Physics2D queries' layer-mask and trigger filtering and their result order (overlaps by z, casts by distance): boxes on
six layers, some triggers, through `OverlapBox`/`OverlapBoxAll`/`OverlapCircle`/`OverlapPoint`, `Collider2D.Overlap`,
`Raycast`, `BoxCast` and `CircleCast`, with `queriesHitTriggers` off once; then again right after three boxes change
layer and two change `isTrigger` (before any step), and after the next step
