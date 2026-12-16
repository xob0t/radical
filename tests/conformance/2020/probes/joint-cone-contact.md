CharacterJoint swing cone and positive low twist limit `contactDistance` semantics at 60 Hz (`solverIterations=7`, `enableProjection=true`).

A kinematic parent connects to a dynamic `0.116 x 0.290 x 0.116` box (`mass=1`, `useGravity=false`, `angularDrag=0.05`) via a `CharacterJoint` (`axis=(-1,0,0)`, `swingAxis=(0,1,0)`, `swing1Limit=10`, `swing2Limit=10`, `lowTwistLimit=5`, `highTwistLimit=45`, `enableProjection=true`).

`zero` sets `contactDistance=0` and drives the child with initial diagonal angular velocity `(0, -3.5, -2.0)` across the 10-degree cone limit for 12 fixed steps.

`explicit` runs side-by-side controls with `contactDistance=0.01` (`small`) and `contactDistance=4.9` (`large`) under the same impulse for 12 fixed steps.

`twist-positive` starts at zero angular velocity (twist 0 degrees, outside `[+5, +45]`) with `contactDistance=0` for 12 fixed steps.
