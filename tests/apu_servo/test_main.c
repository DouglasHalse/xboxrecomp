/* apu_servo: the drift resampler holds its queue target inside the pacer's
 * 1:1 band and reads fractional positions without the two-point blend's
 * distortion (a half-sample linear delay costs 6 dB at 16 kHz and swings at
 * the phase-slip rate: the hiss of issue #39).
 *
 *   cmake -S tests/apu_servo -B build/apu_servo-test
 *   cmake --build build/apu_servo-test --config Debug
 *   ctest --test-dir build/apu_servo-test -C Debug --output-on-failure
 */
#include "apu_servo.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define FS     48000
#define BLOCK  256
#define TARGET 2560.0          /* default for 512 x 8 buffers, 256-frame period */
#define SPAN   4096.0

static int failures;

#define CHECK(name, cond) do { \
    if (!(cond)) { printf("FAIL: %s\n", name); failures++; } \
} while (0)

static int16_t sine16(double n, double f, double amp)
{
    return (int16_t)floor(amp * 32767.0 * sin(2.0 * M_PI * f * n / FS) + 0.5);
}

/* Default target: middle of the pacer's 1:1 band [low, (low+high)/2]. */
static void test_default_target(void)
{
    CHECK("default 512x8", apu_servo_default_target(512, 8, 256) == 2560.0);
    CHECK("default 512x4", apu_servo_default_target(512, 4, 256) == 1280.0);
    /* a target inside the band, not below the low mark (what the 512-frame
     * default was, which held the resampler at its rate limit) */
    CHECK("in band 512x8", apu_servo_default_target(512, 8, 256) >= 2048.0
                             && apu_servo_default_target(512, 8, 256) <= 3072.0);
}

/* Rate 1.0 and the queue on target: the stream passes through untouched. */
static void test_passthrough(void)
{
    static ApuServo s;
    static int16_t all[BLOCK * 8], in[BLOCK * 2], out[BLOCK * 8];
    int b, i, nout, produced = 0, bad = 0;

    for (i = 0; i < BLOCK * 8; i++) {
        all[i] = (int16_t)(i * 37 - 900);
    }
    apu_servo_init(&s, TARGET, SPAN);
    for (b = 0; b < 8; b++) {
        for (i = 0; i < BLOCK; i++) {
            in[i * 2] = in[i * 2 + 1] = all[b * BLOCK + i];
        }
        nout = apu_servo_run(&s, in, BLOCK, (int)TARGET, out, 8 * BLOCK);
        CHECK("passthrough count", nout > 0 && nout <= BLOCK);
        for (i = 0; i < nout; i++) {
            int g = produced + i;
            if (g >= BLOCK * 8)
                break;
            if (out[i * 2] != all[g] || out[i * 2 + 1] != all[g])
                bad++;
        }
        produced += nout;
    }
    CHECK("passthrough covers the stream", produced >= BLOCK * 8 - 2 * APU_SERVO_HALF);
    CHECK("passthrough is exact", bad == 0);
    CHECK("passthrough rate stayed 1", s.rate == 1.0);
}

/* A fractional read position: a 12 kHz sine, rate pushed to ~1.00195 by a
 * queue at half the span above the target (0.4% = 1/span at the limit).
 * Each output frame must match the analytic signal at the position it was
 * read from. */
static void test_fractional(void)
{
    static ApuServo s;
    static int16_t in[BLOCK * 2], out[BLOCK * 8];
    double sig = 0.0, err = 0.0, maxerr = 0.0;
    int b, i, nout;

    apu_servo_init(&s, 0.0, SPAN);
    for (b = 0; b < 400; b++) {
        for (i = 0; i < BLOCK; i++) {
            int16_t v = sine16((double)(b * BLOCK + i), 12000.0, 0.6);
            in[i * 2]     = v;
            in[i * 2 + 1] = v;
        }
        {
            double p0 = s.pos;
            nout = apu_servo_run(&s, in, BLOCK, 2000, out, 8 * BLOCK);
            /* rate after the call is the one the outputs were placed with */
            for (i = 0; i < nout; i++) {
                double p = p0 + i * s.rate;
                double truth = 0.6 * 32767.0 * sin(2.0 * M_PI * 12000.0 * p / FS);
                if (b >= 150) {
                    double e = (double)out[i * 2] - truth;
                    sig += truth * truth;
                    err += e * e;
                    if (fabs(e) > maxerr)
                        maxerr = fabs(e);
                }
            }
        }
    }
    {
        double snr = 10.0 * log10(sig / (err > 0.0 ? err : 1e-30));
        printf("fractional: rate %.6f, SNR %.1f dB, max error %.2f LSB\n",
               s.rate, snr, maxerr);
        CHECK("rate converged", fabs(s.rate - 1.001953) < 1e-5);
        CHECK("SNR over 60 dB", snr > 60.0);
        /* the old two-point blend with its phase wrap landed errors of tens
         * of LSB at the block edge */
        CHECK("no edge glitch", maxerr < 30.0);
    }
}

/* The rate moves the right way: a queue above target drains it, one below
 * target fills it. */
static void test_direction(void)
{
    static ApuServo hi, lo;
    static int16_t in[BLOCK * 2], out[BLOCK * 8];
    int b, i, nhi = 0, nlo = 0;

    memset(in, 0, sizeof in);
    apu_servo_init(&hi, 0.0, SPAN);
    apu_servo_init(&lo, 0.0, SPAN);
    for (b = 0; b < 400; b++) {
        nhi += apu_servo_run(&hi, in, BLOCK, 1024, out, 8 * BLOCK);
        nlo += apu_servo_run(&lo, in, BLOCK, -1024, out, 8 * BLOCK);
    }
    CHECK("queue high raises the rate", hi.rate > 1.0);
    CHECK("queue low lowers the rate", lo.rate < 1.0);
    CHECK("high rate emits fewer frames", nhi < 400 * BLOCK);
    CHECK("low rate emits more frames", nlo > 400 * BLOCK);
}

int main(void)
{
    test_default_target();
    test_passthrough();
    test_fractional();
    test_direction();
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("apu_servo: ok\n");
    return 0;
}
