AudioSource spatial settings on a scene object, a runtime clone and a newly added component.
Checks rolloff and velocity modes, Doppler, spatial blend, spread and stereo pan limits, and how each
distance bounds the other. The serialized emitter has 90 degrees of spread and a pan of -0.25.

The conformance player disables audio. The native `audio_source_icalls` test checks the mixed signal
against offline Unity 2020.3.49f1 `AudioRenderer` measurements. To reproduce the panning measurements,
use stereo output at 48 kHz, Doppler off and a looping mono 1500 Hz sine or a stereo pair with 1500 Hz
on the left and 3000 Hz on the right. Keep the source within the minimum distance for unity gain.
After a change, allow six frames at 50 fps to settle and measure each tone's amplitude on each output
over a whole number of periods. Divide by the input amplitude to get the channel gain.

At 45 degrees to the right and zero spread, each input contributes 0.25882 left and 0.96593 right.
With a source directly ahead and 90 degrees of spread, the stereo pair contributes 0.96593 on each
matching channel and 0.25882 on the opposite channel. Mono averages the two contributions. With nonzero
spread Unity also treats mono as two half-level channels on the dry side of a partial blend.
At exactly zero spatial blend Radical retains its existing 2D mono level, which is higher than Unity's
centred mono level. The native test covers that compatibility boundary separately.
