An Animator with `keepAnimatorStateOnDisable` hides and moves a child, disables its renderer and changes its
alpha. After sleeping it plays a state that leaves the child unkeyed. Write Defaults restores the original
properties after component disable, including after script edits or adding a sibling. With Write Defaults off
the pose stays until a later state restores the defaults. After hierarchy disable the unchanged transform
stays in place, while an edited position returns to the bind pose. Both cases restore visibility.

The hierarchy case records a separate Transform difference. After waking with an unchanged pose Unity
leaves even a later script edit alone across the next keyed clip. Editing the Transform before waking
restores animation. The hierarchy-edit case checks that visibility and position both return to defaults.
