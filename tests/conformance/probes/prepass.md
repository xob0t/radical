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

For the positive spot checks, a Unity 2020.3.49f1 editor fixture ran in batch mode on D3D11 with gamma
colour space, HDR, no MSAA and a 64×64 floating-point target. Its 60° camera and white spotlight shared
the origin and looked along +Z at a quad at Z=2. The base wrote (0.5, 0.5, 0, 0.25). The final returned
the red and alpha channels of `_LightBuffer` at projected screen coordinates. The native test checks
these values rounded to bytes with a three-level tolerance.

With intensity 1, range 10 and a 40° cone, the diffuse and specular readings at Y=32 were
(0.50293, 0.50146) at X=32, (0.24426, 0.06738) at X=48 and zero at X=52. A 90° cone and a
0.48-square ShadowsOnly quad at Z=1 blocked X=32 and X=43, leaving X=48 at (0.46191, 0.12744).
Half shadow strength gave (0.2515, 0.2507) at the centre.

A second Unity 2020.3.49f1 D3D11 check used a ShadowsOnly quad at Z=1 with the built-in cutout
vertex-lit material. A point-sampled two-texel texture had alpha 0 and 192/255, with cutoff 0.5.
At (15,32) and (48,32) a directional light of intensity 0.5 gave red values (0.5, 0).
Setting the texture's X scale to -1 and X offset to 1 gave (0, 0.5). Tint alpha 0.5 let light
through both texels. Restoring tint alpha 1 and switching to the 90° spot gave (0, 0.462).
Raising the cutoff to 0.8 gave (0.461, 0.462). The native test also checks the same silhouette
on a static batch member with a nonzero first submesh and per-draw overrides.
