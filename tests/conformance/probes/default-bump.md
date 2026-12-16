A two-pixel blit samples a material's 2D texture with the ShaderLab default `"bump"`.
The left pixel stores raw RGBA. The right stores the result of `UnpackNormal` mapped
from signed XYZ to RGB. The probe samples an unset property, assigns a white texture,
then clears it to check that the default returns.

Unity 2020.3.49f1 and 6000.3.23f1 on D3D11 both returned (127, 127, 255, 255) for
unset and cleared textures. A separate floating-point readback measured the unpacked
normal as (-0.00392157, -0.00392157, 0.99998460). Desktop normal decoding multiplies
red by alpha before mapping it to signed X, so half alpha would tilt the normal.
