`deltaTime`, `time`, `fixedTime`, `fixedDeltaTime`, `timeSinceLevelLoad` and the FixedUpdates per frame, through
`timeScale` 0 and 0.5 and a `fixedDeltaTime` change (Unity's tick clock, radical#430). `default` logs absolute values
from the first frame, plus `frameCount`, `inFixedTimeStep` and a `maximumDeltaTime` below the frame's delta (Unity
raises it to `fixedDeltaTime`, and under `captureFramerate` it caps neither `deltaTime` nor the FixedUpdates).
`relative` counts frames from the first one whose time is past 0 and logs only what doesn't depend on where the clock
started. `paused` sets the scale to zero in `Awake` and resumes at half speed after three frames.
