A disabled perspective camera targets a 400 by 200 texture. The probe reads the automatic aspect, sets an explicit
aspect and clip distances, and checks the resulting perspective matrix and screen coordinates. It also records the
background colour, the aspect after `ResetAspect` and whether the backend supplies a graphics version string.
