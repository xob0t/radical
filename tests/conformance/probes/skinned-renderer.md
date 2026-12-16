`SkinnedMeshRenderer` material slots, shared mesh, root and ordered bones loaded from a scene.
Checks references after cloning a hierarchy, independent bone arrays with null slots, runtime assignment,
and how the serialized bounds follow a moving root bone.

The `offscreen` case loads and clones a renderer with `updateWhenOffscreen` enabled. It moves a joint
on a triangle with a shared vertex and compares local and world bounds while disabled, after motion,
when switching back to authored bounds and after re-enabling updates.
