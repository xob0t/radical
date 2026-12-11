Trigger and collision exits when one side of a contact goes away. Four pairs, each a survivor and a victim: a victim
visitor in a static trigger (A), a static victim trigger (B), a dynamic victim box resting on a floor (C), and a static
victim floor (D). Every object has a Rigidbody2D and a logger. Each message line names the receiver, whether its
GameObject is active, and `other` by name (`(dead)` when it reads null). The logger also logs its own OnDisable and
OnDestroy. Right after a removal, `overlap` counts what a point query finds at the pair. Pair k (0-3) is activated at
frame k, loses its victim at frame 5 + k and gets it back at frame 10 + k, so no step has two pairs' messages (the order
of several pairs' messages in one step is a rule of its own, not checked here).

Cases `<how>-<when>[-off]`. `how` is `destroy-collider` (`Destroy(collider)`), `destroy-object` (`Destroy(gameObject)`),
`destroy-immediate` (`DestroyImmediate(gameObject)`), `deactivate` (`SetActive(false)`), `disable-collider`
(`enabled = false`) or `unsimulate` (`Rigidbody2D.simulated = false`). `when` is `update` (the probe's Update), `fixed`
(the frame's first FixedUpdate step) or `enter` (the pair's first Enter message, whichever side gets it first). `-off`
runs with `Physics2D.callbacksOnDisable` false. The reversible removals come back from Update (`fixed`: FixedUpdate).

What Unity 6000.3 does:

- A collider that is disabled, deactivated or destroyed (`Destroy` included, though Unity destroys the object later)
  leaves the simulation inside that call. A query right after it doesn't find the collider. With `callbacksOnDisable`
  on, each of its contacts gets OnTriggerExit2D or OnCollisionExit2D inside that call, on both sides, and both objects
  are alive, so `other` is the live collider. A Collision2D exit has no contacts.
  - `Destroy(gameObject)`: the scripts' OnDisable comes first, then the exits, then OnDestroy at the destroy point.
  - `SetActive(false)` and `DestroyImmediate`: the GameObject already reads inactive. The exits come before the
    scripts' OnDisable (the collider comes before the logger in component order).
- During a physics callback (`enter`), nothing is sent from inside the call. The pair's Enter still reaches the other
  side, even an inactive one. The exits follow once that kind of message is out: the trigger exits after the trigger
  Enters, the collision exits after the collision Enters.
- With `callbacksOnDisable` off, those removals send no Exit. A collider that comes back gets a new Enter at the next
  step.
- `Rigidbody2D.simulated = false` is not a disable. Queries stop finding the body's colliders at once, but the exits
  come in the next physics step, like any other contact that ends, and `callbacksOnDisable` off doesn't stop them.
