`GameObject.Find`: a name, a path, a rooted path (from a scene root), inactive objects and parents, and which of several
same-named objects it returns: Unity's active-object list, in the order objects became active (a subtree activated
together in hierarchy order; an object deactivated and activated again after the others; objects made at run time after
those already active; siblings activated together keep that order when reordered later), with renames and `Destroy`
