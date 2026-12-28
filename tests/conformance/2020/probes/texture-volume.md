Checks the Unity 2020 script-created Alpha8 volume through both Texture and Texture3D.
SetPixels followed by Apply retains the CPU copy. A single-voxel update and a second
Apply with discard remove it. The probe also records the default and changed W wrap mode.
The native texture binding test checks D3D11 sampling across slices.
