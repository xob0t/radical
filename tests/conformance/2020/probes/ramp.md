A single walker rounds a corner on a baked floor. The flat control has a level approach. The descent uses a 16 degree ramp with the same footprint. The unassisted case uses that ramp with obstacle avoidance disabled.

At 120 Hz each run records 300 ticks after requesting the path. Each line gives path state, steering target, desired and measured velocity, and position. Vectors use the runner's 0.0001 unit representation. The final check rejects a walker that never reaches the bend.
