Compare the initial sampling settings of a Texture2D, new and serialized render targets and a temporary target.
Change wrap, filter and anisotropy before returning the temporary. The next checkout of the
same size should have the original temporary settings regardless of object reuse.
