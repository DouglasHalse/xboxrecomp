#include "apu_servo.h"
#include "apu_xaudio2.h"

#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Kernel table resolution, entries per input sample. The kernel is read once
 * per tap per output frame, so a table keeps sin() out of the audio path. */
#define PHASES 256

static float s_kernel[APU_SERVO_HALF * PHASES + 2];
static int   s_kernel_ready;

static void kernel_prepare(void)
{
    int i;
    if (s_kernel_ready)
        return;
    for (i = 0; i < APU_SERVO_HALF * PHASES + 2; i++) {
        double d = (double)i / PHASES;
        double v = 0.0;
        if (d < APU_SERVO_HALF) {
            double x = M_PI * d;
            double sinc = d == 0.0 ? 1.0 : sin(x) / x;
            double u = d / APU_SERVO_HALF;   /* 0..1 across one side */
            /* Blackman over the whole kernel: zero at the edges and far
             * below a straight cut's stop-band ripple. */
            double win = 0.42 + 0.5 * cos(M_PI * u) + 0.08 * cos(2.0 * M_PI * u);
            v = sinc * win;
        }
        s_kernel[i] = (float)v;
    }
    s_kernel_ready = 1;
}

static double kernel_at(double d)
{
    double a = fabs(d), sc, fr;
    int i;

    if (a >= APU_SERVO_HALF)
        return 0.0;
    sc = a * PHASES;
    i = (int)sc;
    fr = sc - i;
    return (double)s_kernel[i] + ((double)s_kernel[i + 1] - (double)s_kernel[i]) * fr;
}

static int16_t to_s16(double v)
{
    if (v >= 32767.0) return 32767;
    if (v <= -32768.0) return -32768;
    return (int16_t)(v >= 0.0 ? v + 0.5 : v - 0.5);
}

double apu_servo_default_target(int buf_frames, int count, int period)
{
    int low, high;

    xa2_pacing_marks(buf_frames, count, period, &low, &high);
    return (double)low + (double)(high - low) / 4.0;
}

void apu_servo_init(ApuServo *s, double target, double span)
{
    memset(s, 0, sizeof *s);
    s->rate = 1.0;
    s->target = target;
    s->span = span;
}

int apu_servo_run(ApuServo *s, const int16_t *in, int n, int queued,
                  int16_t *out, int out_max)
{
    double err, want, end;
    int64_t base;
    int produced = 0, j;

    kernel_prepare();

    /* The error moves the playback rate by at most 0.4%, and the rate
     * slews, so the pitch never jumps. Higher rate = fewer output frames per
     * input frame = the queue falls. */
    err = ((double)queued - s->target) / (s->span > 0.0 ? s->span : 1.0);
    want = 1.0 + err * 4.0 * 0.001;
    if (want < 0.996) want = 0.996;
    if (want > 1.004) want = 1.004;
    s->rate += (want - s->rate) * 0.05;

    if (n > APU_SERVO_MAX_IN)
        n = APU_SERVO_MAX_IN;
    if (s->fill > APU_SERVO_TAPS - 1) {
        int drop = s->fill - (APU_SERVO_TAPS - 1);
        memmove(s->hist[0], s->hist[drop],
                (size_t)(s->fill - drop) * sizeof s->hist[0]);
        s->fill = APU_SERVO_TAPS - 1;
    }
    memcpy(s->hist[s->fill], in, (size_t)n * sizeof s->hist[0]);
    base = s->seen - s->fill;
    s->fill += n;
    s->seen += n;
    end = (double)s->seen;

    /* Positions below end - HALF have their whole kernel in hand: the right
     * edge of the kernel sits on the last frame that just arrived, and the
     * left edge reaches at most TAPS-1 frames into hist. No phase is ever
     * wrapped, so a block boundary is not a discontinuity. */
    while (s->pos < end - APU_SERVO_HALF && produced < out_max) {
        double p = s->pos;
        int i0 = (int)floor(p);
        double acc0 = 0.0, acc1 = 0.0, wsum = 0.0;

        for (j = 0; j < APU_SERVO_TAPS; j++) {
            int gi = i0 - APU_SERVO_HALF + 1 + j;
            const int16_t *h;
            double w;

            if (gi < base || gi >= s->seen)
                continue;
            w = kernel_at(p - (double)gi);
            if (w == 0.0)
                continue;
            h = s->hist[gi - base];
            acc0 += w * (double)h[0];
            acc1 += w * (double)h[1];
            wsum += w;
        }
        /* The windowed kernel sums to one at every phase; the divide only
         * matters while the stream's first frames still lack their left
         * neighbours. */
        if (wsum > 0.0 && wsum != 1.0) {
            acc0 /= wsum;
            acc1 /= wsum;
        }
        out[produced * 2]     = to_s16(acc0);
        out[produced * 2 + 1] = to_s16(acc1);
        produced++;
        s->pos += s->rate;
    }
    return produced;
}
