`RectTransform.sendChildDimensionsChange` and `OnChildRectTransformDimensionsChange`, which uGUI's `LayoutGroup` relies
on to lay its children out again when a script sets one's size, and the order of the dimension messages. One action a
frame under an overlay canvas; each line: the message, the behaviour, the frame and whether it came inside the action.
`default`: a direct child's `sizeDelta` set (changed and unchanged), its `anchoredPosition`, `localScale` and an
anchor, a grandchild's size, the parent's own size (its children's messages come before its own), a parent without the
flag, the flag cleared, a stretched child moved in. `inactive`: a disabled behaviour on the parent, a child on an
inactive GameObject, and a behaviour disabled for one change, which all still hear the messages in Unity
