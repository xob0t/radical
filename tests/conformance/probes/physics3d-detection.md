Two offset sphere colliders hang from CharacterJoints under sideways gravity. Switching off
`Rigidbody.detectCollisions` on one body hides its geometry immediately from raycasts.
Both bodies must still swing together under gravity, including after 24 fixed steps.
Restoring detection makes the second sphere visible again.
