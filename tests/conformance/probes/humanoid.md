A generated 55-joint Humanoid rig plays two clips with the same 95 muscle curves and RootT/Q.
The first extracts root motion. The second bakes it into the pose. With automatic motion disabled,
the probe samples the start, midpoint and end of both clips. It queries each HumanBodyBones entry
and records local and world positions and quaternions.

The pose comparison checks all 330 joint samples, including their indices, and reports maximum
position and angular error. An enabled IK pass also records OnAnimatorIK's layer and reads back
the left hand target and weights. One ULP is allowed on the IK record for signed zero. The
analytic limb and look-at solvers are exercised separately in the native Animator test.

The initial golden was recorded with Unity 6000.6.4f1.
