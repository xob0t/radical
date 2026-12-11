`manual`: a director played from `Update`, then `Stop` + `Play` (radical#432). `chain`: a `playOnAwake` director with
wrap mode None, and one played from its `stopped` event. `chain-odd`: the same with a 59/60 s clip, ending off the frame
grid. `chain-activation`: that with an ActivationTrack too (Unity stops it on the update it reaches its end)

`timeline-manual` allows 16 ULPs: after `Stop` + `Play`, Radical's positions are up to about 7 ULPs off Unity's
(1e-7 units), though the director times match exactly.
