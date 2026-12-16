Checks automatic Rigidbody creation and when a ConstantForce wakes and accelerates a sleeping box.
Writes in a default-order FixedUpdate take effect at the next fixed pass. A quarter turn
distinguishes local force and torque from world inputs. Disabling leaves the current pass's
forces intact, while Sleep discards them. The native Physics3D test uses the Unity 2020 ABI.
