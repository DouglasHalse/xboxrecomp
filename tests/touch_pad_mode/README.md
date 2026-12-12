# On-screen pad visibility: the mode and the last-input rule

Exercises `src/video/touch_pad_policy.h` — the decision that puts the Android
on-screen pad on screen or takes it away — without a device.

`RECOMP_TOUCH_PAD` is `off`, `on` or `auto`; `auto` is the interesting one: the
pad follows the input that was used last, so a controller hides it when it is
used and a touch brings it back, and a controller that is merely attached does
not decide anything by itself. The test walks every case from the field,
including a session long enough for SDL's millisecond clock to wrap.

```
tests\touch_pad_mode\run.bat
```

Needs MSVC (the same header is compiled by the Android build).
