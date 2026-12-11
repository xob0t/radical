`Graphics.BlitMultiTap`: a full-screen quad into the destination with texture coordinates from the offsets. A material
that draws the source texel each TEXCOORD (0 to 7) points at shows each coordinate's base, units, direction and z/w, the
destination's orientation, and which of the material's passes is drawn; also `_MainTex`, `_BlurOffsets` and
`RenderTexture.active` afterwards. Four offsets, two, one, then six (more than the quad carries)
