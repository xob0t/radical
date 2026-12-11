The order of Awake, OnEnable, Start and Update among scripts of equal execution order (roots, parents and children,
siblings, several scripts on one GameObject, prefab instances): `initial` the first scene's own objects, `load` a
`LoadScene`, `additive` an additive load, `async` an additive `LoadSceneAsync`, `activate` two inactive scene trees
activated from Update, `instantiate` a prefab instantiated twice, `clone-activate` an inactive clone activated,
`reenable` two scripts disabled and enabled during Update (where they go in the Update list), `reenable-unstarted`
scripts disabled (and some enabled again) before their first Start, `activate-fixed` a tree activated from FixedUpdate,
`director-play` a director played from Update whose activation track turns an object on, `anim-event` an Animator
enabled from Update whose AnimationEvent turns an object on (both also mark the end of each frame, a `WaitForEndOfFrame`
coroutine), `anim-event-late` the same with the LateUpdate of a script on that object that has no Start,
`anim-event-disable` and `anim-event-disable-post` the same with a PlayerLoop system at the end of PreLateUpdate or the
start of PostLateUpdate that turns the object off again that frame (then on again from frame 3's Update). Each script
logs a key that doesn't change between player builds (`f<n>`: its rank in its scene file; `h<n>`: its place in a clone's
hierarchy), since the editor gives new objects random file IDs. Unity's rules: a scene load wakes, starts and updates
its scripts in file order; an activation wakes them by instance ID, highest first (scene-loaded objects in reverse file
order, clones depth first as made); Start runs in the order the scripts were first enabled (one disabled and enabled
again before its Start keeps its place; one still disabled at the pass doesn't start), in the first of Unity's
delayed-call passes (frame start, after each FixedUpdate step's physics, after Update); the per-frame lists keep the
order scripts were enabled in, and one enabled again during a pass waits for the next pass and goes to the end;
`PlayableDirector.Play()` applies nothing itself: the graph is first evaluated in the DirectorUpdate pass
