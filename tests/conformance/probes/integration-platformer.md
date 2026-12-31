A dynamic 2D player lands on a moving kinematic lift, walks, jumps through a one-way ledge,
hits a ceiling, lands on the ledge, then drops into a respawn trigger when the ledge is disabled.
The jump requires a ground contact. The ground normal also drives the Animator's Air and Ground states.

At 50 Hz, compare callback ticks, contact normals and ground stays, solver and interpolated positions,
velocity, lift travel, Animator state and the resulting child pose through tick 120.
