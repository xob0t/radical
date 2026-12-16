Disables 64 temporary rigid bodies in creation order, then leaves one fixed step before
adding a slightly offset stack of eight boxes. PhysX reuses released shape slots, so
the order of removal affects the contacts in the new stack. After 40 steps the top box
must reach the same position in both cases. The gaps case interleaves empty GameObjects
with the original bodies to vary their object IDs without changing the physics scene.
