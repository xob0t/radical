Stationary carving Capsule `NavMeshObstacle` geometry and agent avoidance around a carved capsule.

`shape` bakes a 20x20 flat floor (`agentRadius=0.4`, `agentHeight=1.8`) with four stationary carving Capsule obstacles: a unit-scale obstacle `A`, a yaw-rotated non-uniformly scaled obstacle `B`, and two elevated obstacles `CLow` (bottom at `y=1.5 <= 1.8`) and `CHigh` (bottom at `y=2.0 > 1.8`). After carving settles it records the triangulation summary, sorted hole boundary vertices around each obstacle, and `NavMesh.SamplePosition` probes around `A`, `B`, `CLow`, and `CHigh`.

`ramp` runs a 120 Hz `NavMeshAgent` (`speed=5`, `radius=0.5`, `height=2.0`, `acceleration=50`, high-quality obstacle avoidance) for 226 ticks down a 16-degree ramp into a 90-degree bend with a stationary carving Capsule obstacle placed off the landing closer than the far landing wall without blocking the path ray.
