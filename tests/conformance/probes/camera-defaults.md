Adds a `Camera` at runtime via `GameObject.AddComponent<Camera>()` and verifies its default properties (`orthographic`,
`fieldOfView`, `orthographicSize`, clip planes, `depth`, `clearFlags`, `cullingMask`, `backgroundColor`, `rect`,
`targetTexture`, `allowHDR`, `renderingPath`, `usePhysicalProperties`, `depthTextureMode`, `lensShift`) and that
`WorldToScreenPoint` projects in perspective without explicitly setting `orthographic = false`.
