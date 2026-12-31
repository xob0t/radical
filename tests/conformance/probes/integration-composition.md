Two orthographic cameras share a 64 by 32 render texture. The first draws two overlapping
sprites cut from a single two-color texture. Check their order and alpha blend, reverse the
order, then overlay a third sprite using a depth-only clear. A single particle is emitted
into the overlay camera's layer and cleared again. Read back interior pixels, quantized to
quarter intensity to avoid a one-byte GPU rounding difference.
