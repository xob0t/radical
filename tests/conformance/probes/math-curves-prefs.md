Checks `PlayerPrefs` (`SetInt`/`GetInt`/`SetFloat`/`GetFloat`/`SetString`/`GetString`/`HasKey`/`DeleteKey`,
cross-type reads, type overwrites, empty/special strings, and defaults), `Gradient` (`Blend`/`Fixed`/`PerceptualBlend`,
key sorting, clamping, empty/1-key/8-key gradients, `Equals`), `AnimationCurve` (empty/1-key, wrap modes with non-zero
start time, step `Infinity` tangents, weighted keyframes, `AddKey`/`MoveKey`/`RemoveKey`/`SmoothTangents`/`CopyFrom`/
`ClearKeys`), and native `Quaternion` and `Matrix4x4` bindings (`LookRotation`, `FromToRotation`, `Slerp`/`Lerp`/
`RotateTowards`, `Euler`/`eulerAngles`/`ToAngleAxis`/`Inverse`, `TRS`/`SetTRS`/`ValidTRS`/`lossyScale`/`rotation`/
`inverse`/`Inverse3DAffine`/`Ortho`/`Perspective`/`Frustum`/`LookAt`/`transpose`/`determinant`/`isIdentity`).
