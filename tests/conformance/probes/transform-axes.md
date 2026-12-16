Checks world and local rotation about an axis, including the position change in the three-argument
`RotateAround` overload. A rotated parent distinguishes the obsolete `RotateAroundLocal` parent-space
axis from `Rotate(..., Space.Self)`. Records both vectors from `Vector3.OrthoNormalize` for a projection and for
zero, parallel and tiny inputs. The separate `orbit` case checks the two rotations
that use Unity 6's internal native-pointer overload.

The `rotation` case records non-unit quaternion assignments in local and world space,
including a rotated parent, and exercises all four matrix branches in `LookRotation`.
