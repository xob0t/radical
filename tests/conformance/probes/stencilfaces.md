Two-sided stencil and culling: which faces a Stencil block's `CompFront`/`PassFront` and `CompBack`/`PassBack` reach,
and which ones `Cull Back` and `Cull Front` remove, for a camera rendering into a RenderTexture (D3D draws it upside
down, which turns the winding on the target) and to the screen. Quads clockwise and counter-clockwise on the screen
write stencil 7 on front faces and 1 on back faces, then red and green show each value; two more pairs show what each
cull mode keeps. Each quadrant's centre is logged, from the RenderTexture and from the screen
