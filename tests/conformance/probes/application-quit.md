Calls `Application.Quit()` twice in the first Update and writes the result from `OnApplicationQuit`.
The requests return and LateUpdate runs before the message. Unity's frame count has advanced by one.

The active probe and a disabled behaviour on an active object each receive one message. An object deactivated
after Awake, one never activated and one destroyed before shutdown receive none. The probe accepts either order
of the two callbacks and leaves the output open so a duplicate or unexpected callback fails the run.
