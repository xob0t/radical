SpringJoint2D. `collision`: `enableCollision` off keeps joined bodies apart (a trigger on one, a solid on the other) and
a joint with no connected body off every collider without a Rigidbody2D; on, both touch. `autoconfig`: a joint added at
run time (its defaults: `autoConfigureConnectedAnchor` off), the distance and connected anchor auto configuration
computes at each setter and again when the joint is next made (a body moved in between), and when it doesn't (turning
`autoConfigureDistance` on). `break`: `breakForce` exceeded with each `JointBreakAction2D`, `OnJointBreak2D` and the
joint after it. `spring`: bodies on springs, centred, off-centre (the anchor's leverage) and with a mass change
