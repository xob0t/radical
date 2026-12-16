Pose four locked joints after their first physics step. Reassign the same twist or
swing axis, disable automatic anchor configuration, or leave the control untouched.
On release, check the new reference rotation, the position returned by the solver
and the separate connected anchor reported to the script.

Unity 2020.3.49f1 keeps the 60° pose for all three writes. Both axis setters report
the displaced automatic anchor at x = 0.25 while the solver returns the body to
x = 0. Unity 6 keeps the original frame for these writes. The connected-body
check distinguishes that behaviour from unsupported native receiver calls.
The [native test](../../physics3d/rigidbody_test.cpp) checks the Unity 2020 bindings.
