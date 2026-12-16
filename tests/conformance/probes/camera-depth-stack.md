Three orthographic cameras share a 16x16 target. The first writes a near red quad on the left.
The second draws a farther green quad across both halves and runs a pass-through image effect.
The last draws a still farther blue quad with no clear. With Nothing on the middle camera,
the left remains red and the right turns green. With Depth both halves turn green. Both runs
check the colour before and after the last camera, so the effect must preserve incoming depth
and leave its own depth for later cameras.

The first effect sees the original target as its source and a distinct destination.
Hidden D3D11 editor probes on Unity 2020.3 and Unity 6 gave the same result with 16-bit
and 24-bit depth requests. An HDR camera converting to ARGB32 instead used an independent
HDR source and the original target as the destination. Its green quad covered both halves
and the blue quad covered only the right half, testing against the first camera's depth.
The native camera_stacking test checks both paths with prefilled pooled targets.
