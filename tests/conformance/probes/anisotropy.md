A shader samples a texture with increasing red values per mip using gradients of 0.5 and
32 texels. The probe compares the selected levels on the same device since hardware filtering
can vary. It checks the quality override, preservation of the texture's own setting, levels
above the forced minimum, zero anisotropy and point filtering.
