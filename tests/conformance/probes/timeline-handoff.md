A Timeline takes over a running controller. Stop or unbind the track, disable the Animator for one
frame, then return control to an empty state and optionally resume the track. Record the root and
child positions and the renderer alpha. The controller can restore its own defaults. The old track
must leave the last pose in place, including properties the controller never bound.
