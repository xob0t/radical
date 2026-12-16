Float parameters driven by Animator clip curves. Sample a keyed state, a blend tree,
a transition to an unkeyed state, and states with Write Defaults on and off. Compare
script writes and both parameter lookup overloads.

A curve anywhere in the controller owns its parameter even when the active state
has no such curve. Ordinary script writes have no effect. The ramp reaches 6 at
half time. An unkeyed state holds 6 with Write Defaults off and restores 2 with
it on. A quarter blend from 6 to 12 gives 7.5, and the midpoint of the transition
from 12 to the default gives 7.
