Two identical forks of locked CharacterJoints start at rest. One has a kinematic hub.
After one step, displace every node by the same offsets in both forks and release that hub.
Matching the all-dynamic control on the first correction step checks that the switch leaves
the order of the constraints intact. An isolated body also checks that the last completed
kinematic move carries through release while a pending target is discarded.

The [native counterpart](../../physics3d/rigidbody_test.cpp) also checks the first
correction against Unity 2020 with the fork's hierarchy visiting the branches in a
different order from the prefab's serialized joints.

A Unity 2020.3.49f1 variant sets the hub's layer to 2 just before release,
then sets `collisionDetectionMode` to `ContinuousDynamic` immediately after it.
The nine links agreed with the control within 0.00000036 units on the next
step, with identical linear and angular velocities. The native regression
also checks the layer mask and returns to discrete mode on the same actor.
