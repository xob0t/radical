`Physics2D.IgnoreCollision` waking sleeping bodies, symmetric refiltering, no-op preservation, and self-ignore: a
sleeping dynamic box resting on a static floor stays asleep across self-ignore and no-op `false` calls, then wakes and
falls through on `IgnoreCollision(floor, box, true)` (`OnCollisionExit2D`); a sleeping zero-gravity dynamic box
overlapping a static box while ignored wakes, resolves the overlap, and fires `OnCollisionEnter2D` on
`IgnoreCollision(ovFloor, ovBox, false)`.
