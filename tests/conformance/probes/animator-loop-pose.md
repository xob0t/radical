The same clip is sampled at quarter intervals under all four combinations of Loop Time (bit 0)
and Loop Pose (bit 1). With both enabled, the correction removes the linear drift of the root
position, child position and sprite alpha while retaining the scale curve's ease. Noncommuting
quaternion keys test the order and interpolation of the rotation correction. A second joint uses
Euler keys. The Animator writes the root directly with root motion disabled.
