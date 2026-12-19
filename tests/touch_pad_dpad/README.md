# On-screen pad: D-pad held direction and per-finger union

Exercises `src/video/touch_pad_dpad.h` — the D-pad's per-finger direction
state and the union that `apply_buttons()` turns into the pad report — without
a device.

The rows replay issue #47's failing gesture (hold D-pad up, press and release
A, move across the face diamond, press START: the held direction stays on
until the D-pad finger lifts), the single-finger slide path (small moves hold
the direction, a slide past `TOUCH_DP_SWITCH` reaches diagonals), two fingers
on the D-pad holding two directions, the same arrow from two fingers, corner
and centre landings, and `release_all()`.

```
tests\touch_pad_dpad\run.bat
```

Needs MSVC (the same header is compiled by the Android build).
