/* Drift resampler for the SDL2 audio backend (RECOMP_AUDIO_RESAMPLE).
 *
 * The game's APU is paced by the host clock; the device drains its queue on
 * its own crystal. Nothing else in the path reconciles the two: a device a
 * few hundred ppm faster empties the queue (a crackle each time), a slower
 * one rides the high mark and holds the extra latency forever. Resampling by
 * a fraction of a percent, steered by how far the queue sits from its target,
 * is what absorbs the difference without a click.
 *
 * Fractional positions are read through a Blackman-windowed sinc: a two-point
 * linear blend across a fractional phase is a half-sample delay at worst,
 * which costs 6 dB at 16 kHz and swings with the phase slip rate (96 Hz at
 * 0.2%) -- a hiss on top of the music, measured at issue #39.
 */
#ifndef APU_SERVO_H
#define APU_SERVO_H

#include <stdint.h>

#define APU_SERVO_TAPS   32   /* even: half either side of the read position */
#define APU_SERVO_HALF   (APU_SERVO_TAPS / 2)
#define APU_SERVO_MAX_IN 256  /* the monitor hands over one EP period */

typedef struct ApuServo {
    double  rate;        /* input frames read per output frame */
    double  pos;         /* input position of the next output frame */
    double  target;      /* queue depth the rate steers toward, frames */
    double  span;        /* queue depth at which the error reaches its limit */
    int64_t seen;        /* input frames handed over so far */
    int     fill;        /* valid frames in hist */
    int16_t hist[APU_SERVO_TAPS - 1 + APU_SERVO_MAX_IN][2];
} ApuServo;

/* Default queue target for a device buffer of buf_frames held count deep and
 * fed a period of `period` frames: the middle of the pacer's 1:1 band, where
 * the APU runs at the host clock. Below that band the pacer runs the APU
 * ahead, above its middle it holds it back; a target outside the band makes
 * the servo fight the pacer and runs the resampler at its limit for as long
 * as the port plays. */
double apu_servo_default_target(int buf_frames, int count, int period);

void apu_servo_init(ApuServo *s, double target, double span);

/* Resamples n (<= APU_SERVO_MAX_IN) input frames, steering the rate from
 * `queued` (frames waiting in the device queue before this submit). Writes at
 * most out_max frames and returns how many were written. */
int apu_servo_run(ApuServo *s, const int16_t *in, int n, int queued,
                  int16_t *out, int out_max);

#endif
