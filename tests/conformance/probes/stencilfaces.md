Two-sided stencil and culling: which faces a Stencil block's `CompFront`/`PassFront` and `CompBack`/`PassBack` reach,
and which ones `Cull Back` and `Cull Front` remove. Quads clockwise and counter-clockwise on the screen write stencil 7
on front faces and 1 on back faces, then red and green show each value; two more pairs show what each cull mode keeps.
Each quadrant's centre is logged. `texture`: the camera renders into a RenderTexture (D3D draws it upside down, which
turns the winding on the target). `screen`: the camera renders to the screen, read in `WaitForEndOfFrame`
