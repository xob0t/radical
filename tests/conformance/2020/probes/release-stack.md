Destroy a group of 64 temporary rigid bodies, allow a physics step for PhysX
to recycle their slots, then simulate a slightly offset stack of eight boxes.
Compare the top box after 40 steps. The flat group has 64 siblings. In the
paired group, each odd-numbered body is a child of the preceding one.
The control disables individual siblings in order 1, 0, 3, 2 and so on.
Unity 2020.3.49f1 gives the same result for the paired group and the control.
The flat group produces a different position. Requires RADICAL_PHYSICS3D.
