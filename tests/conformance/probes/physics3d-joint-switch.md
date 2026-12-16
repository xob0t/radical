Two identical forks of locked CharacterJoints start at rest. One has a kinematic hub.
After one step, displace every node by the same offsets in both forks and release that hub.
Matching the all-dynamic control on the first correction step checks that the switch leaves
the order of the constraints intact. An isolated body also checks that the last completed
kinematic move carries through release while a pending target is discarded.

The [native counterpart](../../physics3d/rigidbody_test.cpp) also checks the first
correction against Unity 2020 with the fork's hierarchy visiting the branches in a
different order from the prefab's serialized joints.
