Checks a rotated, scaled box on a baked navigation surface. Samples both its old and new positions and tests whether a path must go around it before and after movement, deactivation, reactivation and destruction.

After the box moves, a path across the tile boundary checks that both turns follow the box even when carving splits the portal into the next tile.
