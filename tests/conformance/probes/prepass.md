The editor requests legacy deferred lighting on a perspective camera facing a quad
with only `PrePassBase` and `PrePassFinal`. Unity 6 converts the camera to Forward
when building the player. The centre pixel stays red (the camera clear). A normal
pass would be olive and the equal-depth final pass with no LDR lights would be cyan.
The probe also checks that the quad's renderer can switch to ShadowsOnly, disable receiving
and restore both properties. It logs a failure if either property fails to round-trip.
Unity 6 cannot exercise the positive rendering path. The native `legacy_prepass` D3D11 test
checks direct diffuse and specular light, hard and soft shadows, shadow distance, cutouts,
masks, depth and fallback on cameras that retain the legacy path. The `lighting` test covers
variant selection.
