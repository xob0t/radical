The probe keys the same asymmetric Euler angles on a child Transform in all six
`m_RotationOrder` values. In the player these become Transform attribute 4 with the
order in `GenericBinding.customType`. Actors 0 through 5 cover XYZ, XZY, YZX, YXZ,
ZXY and ZYX. Actors 6 and 7 use the editor defaults for raw and baked Euler curves.
Actors 8 and 9 sample two more raw triples.

Actors 10 through 12 use XYZ. A half-weight override blends the two quaternions.
A half-weight additive layer samples a moving clip at half time relative to its first
frame. Unity scales the relative quaternion's vector part and keeps its scalar part
before normalization. A loop-blended clip exercises both endpoints at half time.

Legacy Animation uses ZXY for raw, plain and baked curves, even with explicit order 0
on the fourth clip. A Timeline AnimationTrack uses order 0. The localEulerAngles setter
and Quaternion.Euler use ZXY. Each line records local quaternion components multiplied
by 100000 and rounded to integers.
