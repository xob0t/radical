`identifier` checks that two reads of `SystemInfo.deviceUniqueIdentifier` return the same non-null string.
The probe logs only the two boolean results. Radical returns Unity's `SystemInfo.unsupportedIdentifier`
without reading hardware or user identifiers.

`SystemInfo`'s graphics capabilities, as Unity's Direct3D 11 player reports them: the questions games and Standard
Assets' image effects ask in their support checks (`PostEffectsBase.CheckSupport`: `SupportsRenderTextureFormat(Depth)`,
`graphicsShaderLevel`, `supportsComputeShaders`). The conformance player is built for Direct3D 11 only, the API Radical's
PC backend stands for. Values that depend on the GPU or its driver (names, memory, anisotropy, ray tracing) aren't
logged. Radical's answers come from `runtime/gfx/caps.cpp`; the Vita's (sceGxm) are documented there, since Unity
can't record them.

- `device`: the device type, shader level, UV and depth conventions, NPOT support, size limits, mirror-once wrapping,
  load/store actions, hidden surface removal, 32-bit indices.
- `rt-formats`: `SupportsRenderTextureFormat` and `SupportsBlendingOnRenderTextureFormat` for every render texture
  format Radical's D3D11 backend draws into at its precision or better.
- `missing`: what Direct3D 11 has that Radical's D3D11 backend doesn't do yet: compute, geometry and tessellation
  shaders, 3D and array textures, instancing, shadows and shadow maps, motion vectors, more than one colour target,
  random-write targets, `CopyTexture`, multisampled textures, async readback, graphics fences, and the integer and
  16-bit UNorm render texture formats. Radical reports these missing, so games keep to the paths it draws.
