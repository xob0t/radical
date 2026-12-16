The first physics step after displacing one tip of a five-body fork by 0.125.
The four locked CharacterJoints in the fork start inactive. First enable four
unrelated sibling joints one by one, synchronizing after each to control their
registration order. Activate a fifth, unrelated joint outside the group to keep
the world populated, except in the `empty` case. Vary only the history before
activating the fork. There is no contact between the fork and these other bodies.

In Unity 2020.3.49f1, disabling children individually in `forward` order,
disabling the parent (`disable`), destroying it immediately (`destroy`) and
disabling and re-enabling it in one step (`toggle`) all produce the same first
correction. Disabling children in `reverse` order, keeping the group active
(`keep`) and destroying the group with no other actors present (`empty`) give
a second distinct correction. For example, link 0 moves 0.0001 along X in the
first set and 0.0021 in the second. The probe checks both coordinates on all
five links at 1e-4 precision. Using siblings under one parent avoids relying on
the order in which Unity tears down independent scene roots.

The `pairs` and `deferred` cases arrange the same four joints as two parent-child
pairs after registration. Destroying the group immediately or at the end of the
frame matches the `pair-order` control, which disables the flat siblings in order
1, 0, 3, 2. Both runs allow a populated simulation step after destruction before
activating the fork.

The `scene-forward` and `scene-reverse` cases load a replacement scene in Single
mode. The runner, the inactive fork and a spare marker survive via
`DontDestroyOnLoad`. The editor sorts four initially active joints by their
serialized IDs and distributes them alternately between two scene roots.
Disabling them in ascending or descending ID order reproduces the corresponding
flat control. Explicit disable order avoids relying on which independent root
Unity destroys first during scene unload.

The `setactive-pairs` case arranges the same parent-child pairs (with `Rigidbody`
added before `CharacterJoint` on each node) and deactivates the parent group via
`SetActive(false)` before activating the fork.

The `multi-destroy` case connects four root `CharacterJoint`s (`root1..4`) to a
shared `Rigidbody` on `root0` and destroys them in order
`DestroyImmediate(root0); DestroyImmediate(root1..4)` in the same step before
activating the fork.
