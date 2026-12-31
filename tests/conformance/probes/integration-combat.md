An Animator clip drives three strike windows via AnimationEvents that reuse a single pooled
trigger hitbox against a dynamic 2D target with knockback and invulnerability frames. The first
two windows close early via events (cancelling the expiry coroutine), window 2 is blocked by
invulnerability, and window 3 hits after invulnerability ends and returns the hitbox on its own
expiry timer.
