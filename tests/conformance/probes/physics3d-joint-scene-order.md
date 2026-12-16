Load a scene with eight active CharacterJoints whose sibling order is the reverse
of their serialized order. Keep a ninth joint active while disabling the other
eight one at a time in forward or reverse sibling order. PhysX reuses their
constraint IDs for a branched chain of locked joints. The first correction of
a displaced branch and tip distinguishes the two orders. Requires RADICAL_PHYSICS3D.

Unity 2020.3.49f1 and 6000.3.23f1 both placed the branch at Y = 0.9946 and
the tip at X = 1.0173 for forward release. Reverse release gave Y = 0.9901
and X = 1.0192. Registering active joints in sibling order swaps these results.
