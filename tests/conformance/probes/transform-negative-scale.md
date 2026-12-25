# transform-negative-scale

Verifies `Transform.rotation` getter/setter, `lossyScale`, `TransformDirection`, `TransformVector`, `SetParent(..., true)`, and `BoxCollider2D.bounds` under negative and zero ancestor scales (`(-1,1,1)`, `(1,-1,1)`, `(-1,-1,1)`, `(-1,1,-1)`, `(-1,-1,-1)`, `(-2,1,1)`, `(0,1,1)`, `(0,-1,1)`), rotated parents, and 2-level hierarchies.
