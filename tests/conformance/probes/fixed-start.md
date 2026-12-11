When a script that was enabled after one of Unity's Start passes gets its Start, if a FixedUpdate, Update or LateUpdate
pass reaches it before the next Start pass: two scripts with FixedUpdate and one without, activated from the probe's
FixedUpdate (`fixed`), its WaitForFixedUpdate coroutine after a step that isn't the frame's last (`wait`; `steps` at
five steps a frame) or after the last (`wait-last`), its Update (`update`), a yield-null coroutine (`coroutine`), its
LateUpdate (`late`), and PlayerLoop systems at the start of FixedUpdate (`loop-fixed`) and the end of EarlyUpdate
(`loop-early`). Unity's rule: a script enabled before a FixedUpdate, Update or LateUpdate pass began but not started
yet gets its Start in that pass, just before its first message, at its place in the list; one without that message
waits for the next Start pass (frame start, after each fixed step's physics, after Update). One enabled during a pass
skips that pass (`fixed`: the next Start pass starts it)
