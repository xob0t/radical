Engine components Radical doesn't model (`AudioLowPassFilter` enabled and `AudioHighPassFilter` disabled in the data):
`GetComponent<T>()` finds each, `enabled` and `isActiveAndEnabled` read the data, a write reads back; the same on an
`Instantiate` copy, which keeps each filter's state
