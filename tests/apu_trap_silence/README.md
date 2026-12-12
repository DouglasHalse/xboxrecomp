# apu_trap_silence

A trapped front end (a voice idle under `FETFORCE1`, DirectSound's service
routine late) or a held sequencer (SECTL off between the SSL stop and the
restart) leaves the frame thread with nothing to render. The port pushes
straight to the device queue, so a frame with no emit is a hole the device
hears -- unlike xemu, whose device pulls from a ring buffer in guest memory.

`RECOMP_APU_TRAP_SILENCE` fills the frame instead. The fill takes the same path
a rendered frame takes: the frame counter advances, the 8-frame gate builds the
period, the pacer spends the frame's credit. A trap then costs samples, not
time, and the queue only has to cover jitter.

This test pins the mechanism, not the sound:

| pass | `=0` (the port before) | `=1` (the fill) |
|---|---|---|
| 64 trapped frames | 0 periods, 0 us of pacer credit | 8 periods, 42,664 us |
| 8 light frames after | 1 period | 1 period, boundary unchanged |
| one held frame | no emit | one silent frame |

The off arm is the negative control -- without it, the on arm would pass on a
build that emits nothing at all.

Whether filling is better than the hole is a device question; `audio_stats.log`
carries `trapped`, `held`, `gap_max_ms` and the queue to answer it.
