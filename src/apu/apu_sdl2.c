/**
 * SDL2 Audio Output Backend (POSIX hosts)
 *
 * The xa2_* contract of apu_xaudio2.h on macOS and Linux: the APU frame
 * thread hands over one EP period (256 stereo frames) at a time, and the
 * device queue paces it (mcpx_apu_pace_step reads xa2_queued_samples).
 * SDL's push API (SDL_QueueAudio) is the queue; its device thread pulls one
 * device buffer per callback and pads a short pull with silence, which is
 * why the pacing marks keep at least one device buffer queued.
 *
 * Headless runs (RECOMP_HEADLESS=1) use SDL's "dummy" driver unless
 * SDL_AUDIODRIVER is already set: it drains the queue in real time without
 * a device, so pacing behaves as on a real device and nothing reaches the
 * speakers. SDL_AUDIODRIVER=coreaudio (or pulseaudio, pipewire)
 * with RECOMP_HEADLESS=1 is the way to hear a headless run.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "apu_xaudio2.h"

#if !defined(_WIN32)

#include <SDL.h>
#include <time.h>

#define SDLA_SAMPLE_RATE   48000
#define SDLA_CHANNELS      2
/* Device buffer size and count: the same defaults and knobs as the XAudio2
 * backend (512 x 4: 10.7 ms per buffer, 43 ms queued at the high mark). The
 * count is a pacing mark here, not a slot limit: SDL's queue is unbounded. */
#define SDLA_BUF_SAMPLES_DEFAULT 512
#define SDLA_NUM_BUFS_DEFAULT    4
#define SDLA_BUF_SAMPLES_MIN     128
#define SDLA_BUF_SAMPLES_MAX     4096
#define SDLA_NUM_BUFS_MIN        2
#define SDLA_NUM_BUFS_MAX        32
/* RECOMP_AUDIO_QUEUE_MS: how much audio the queue holds, in time. A HAL that
 * grants 256 or 1024 samples where the port asked for 512 turns a fixed buffer
 * count into a different depth on every phone; this is the depth, and the count
 * is what reaches it. 0 keeps the count as given. */
#define SDLA_QUEUE_MS_MAX        500

static SDL_AudioDeviceID g_dev;
static int       g_buf_samples = SDLA_BUF_SAMPLES_DEFAULT;
static int       g_num_bufs    = SDLA_NUM_BUFS_DEFAULT;
static int       g_queue_ms;        /* RECOMP_AUDIO_QUEUE_MS, 0 = not set */
static int       g_initialized;
static int       g_audio_opened;    /* this backend brought SDL audio up */
static int       g_frames_written;  /* periods handed to the queue */
static unsigned  g_underruns;
static uint64_t  g_samples_queued;  /* samples handed to the queue, ever */
static int       g_dry;
static int64_t   g_underrun_logged_ms;

/* Drift servo (RECOMP_AUDIO_RESAMPLE=1). The game's APU runs on the emulated
 * clock and is frame-locked; the device runs on its own crystal. Nothing else
 * in the path reconciles the two: a device faster by 100 ppm empties the queue
 * every few minutes (a crackle each time), a slower one rides the high mark and
 * holds the extra latency forever. This resamples by a fraction of a percent,
 * steered by how far the queue sits from the target, which is the only way to
 * remove the difference without a click. */
#define RS_MAX_FRAMES 8192
static int       g_servo = -1;
static double    g_rate = 1.0;
static double    g_phase;
static int16_t   g_prev[2];
static int16_t   g_ext[RS_MAX_FRAMES * 2];
static int16_t   g_rs[RS_MAX_FRAMES * 2];
/* RECOMP_AUDIO_TARGET_FRAMES: where the servo holds the queue. 0 keeps the
 * one-buffer target (what the port shipped); the pacer's marks were sized for
 * the device buffer, so a target above one buffer only holds with a raised
 * RECOMP_AUDIO_BUF_COUNT. */
static int       g_target_frames;

/* Post-resampler tap (RECOMP_AUDIO_WAV_OUT): what the device queue is handed
 * after the drift servo, next to the pre-servo dump apu_wav.c writes. The two
 * files differ only by the servo, so a noise in one and not the other is the
 * servo's own contribution. Only diagnostic builds set it. Writes happen on
 * the APU frame thread; the close runs after the audio thread is gone. */
static FILE    *s_out_fp;
static uint64_t s_out_frames;
static uint64_t s_out_cap;          /* 0 = uncapped */
static uint64_t s_out_refresh;

static void out_le16(uint8_t *p, unsigned v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}

static void out_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void out_header(void)
{
    uint8_t h[44];
    uint32_t data = (uint32_t)(s_out_frames * SDLA_CHANNELS * 2);

    memcpy(h, "RIFF", 4); out_le32(h + 4, 36u + data);
    memcpy(h + 8, "WAVEfmt ", 8); out_le32(h + 16, 16); out_le16(h + 20, 1);
    out_le16(h + 22, SDLA_CHANNELS); out_le32(h + 24, SDLA_SAMPLE_RATE);
    out_le32(h + 28, SDLA_SAMPLE_RATE * SDLA_CHANNELS * 2);
    out_le16(h + 32, SDLA_CHANNELS * 2); out_le16(h + 34, 16);
    memcpy(h + 36, "data", 4); out_le32(h + 40, data);
    fseek(s_out_fp, 0, SEEK_SET);
    fwrite(h, 1, sizeof h, s_out_fp);
    fseek(s_out_fp, 0, SEEK_END);
}

static void out_close(void)
{
    if (!s_out_fp)
        return;
    out_header();
    fclose(s_out_fp);
    s_out_fp = NULL;
    fprintf(stderr, "[AUDIO-WAV] closed out tap: %.2f s\n",
            (double)s_out_frames / SDLA_SAMPLE_RATE);
}

static void out_atexit(void) { out_close(); }

static void out_open(const char *path, double secs)
{
    if (!path || !*path || s_out_fp)
        return;
    s_out_fp = fopen(path, "wb");
    if (!s_out_fp) {
        fprintf(stderr, "[AUDIO-WAV] cannot open %s\n", path);
        return;
    }
    s_out_frames = 0;
    s_out_cap = secs > 0 ? (uint64_t)(secs * SDLA_SAMPLE_RATE + 0.5) : 0;
    s_out_refresh = SDLA_SAMPLE_RATE;
    out_header();
    atexit(out_atexit);
    fprintf(stderr, "[AUDIO-WAV] writing %s (post-resampler, 48000 Hz s16 stereo%s)\n",
            path, s_out_cap ? ", capped" : "");
}

static void out_write(const int16_t *samples, int count)
{
    uint8_t buf[1024 * SDLA_CHANNELS * 2];

    if (!s_out_fp || !samples || count <= 0)
        return;
    while (s_out_fp && count > 0) {
        int n = count > 1024 ? 1024 : count, i;
        if (s_out_cap && s_out_frames + (uint64_t)n > s_out_cap)
            n = (int)(s_out_cap - s_out_frames);
        for (i = 0; i < n * SDLA_CHANNELS; i++) {
            buf[2 * i] = (uint8_t)samples[i];
            buf[2 * i + 1] = (uint8_t)((uint16_t)samples[i] >> 8);
        }
        fwrite(buf, (size_t)SDLA_CHANNELS * 2, (size_t)n, s_out_fp);
        s_out_frames += (uint64_t)n;
        samples += n * SDLA_CHANNELS;
        count -= n;
        if (s_out_cap && s_out_frames >= s_out_cap) {
            out_close();
            break;
        }
        if (s_out_frames >= s_out_refresh) {
            out_header();
            s_out_refresh = s_out_frames + SDLA_SAMPLE_RATE;
        }
    }
}

static int env_int(const char *name, int def, int lo, int hi)
{
    const char *e = getenv(name);
    int v;
    if (!e || !*e) return def;
    v = atoi(e);
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return v;
}

static int env_named(const char *name)
{
    const char *e = getenv(name);
    return e && *e;
}

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int xa2_init(void)
{
    SDL_AudioSpec want, have;
    const char *e, *driver;

    if (g_initialized) return 1;

    g_buf_samples = env_int("RECOMP_AUDIO_BUF_SAMPLES", SDLA_BUF_SAMPLES_DEFAULT,
                            SDLA_BUF_SAMPLES_MIN, SDLA_BUF_SAMPLES_MAX);
    g_num_bufs = env_int("RECOMP_AUDIO_BUF_COUNT", SDLA_NUM_BUFS_DEFAULT,
                         SDLA_NUM_BUFS_MIN, SDLA_NUM_BUFS_MAX);
    g_queue_ms = env_int("RECOMP_AUDIO_QUEUE_MS", 0, 0, SDLA_QUEUE_MS_MAX);
    /* Off until it has been measured on a device: the servo changes what the
     * speakers hear, and a port should not ship that on a guess. */
    g_servo = env_int("RECOMP_AUDIO_RESAMPLE", 0, 0, 1);
    g_target_frames = env_int("RECOMP_AUDIO_TARGET_FRAMES", 0, 0,
                              SDLA_BUF_SAMPLES_MAX * SDLA_NUM_BUFS_MAX);

    /* SDL installs SIGINT/SIGTERM handlers that only post SDL_QUIT, which
     * nothing reads in a headless run; keep the default handlers so Ctrl-C
     * still ends the process. */
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");

    /* Headless: no speakers unless the caller names a driver. Must be set
     * before the audio subsystem starts; 0 keeps an existing value. */
    e = getenv("RECOMP_HEADLESS");
    if (e && *e && *e != '0')
        SDL_setenv("SDL_AUDIODRIVER", "dummy", 0);

    if (!SDL_WasInit(SDL_INIT_AUDIO)) {
        if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
            fprintf(stderr, "[SDL2] audio init failed: %s\n", SDL_GetError());
            return 0;
        }
        g_audio_opened = 1;
    }

    memset(&want, 0, sizeof(want));
    want.freq     = SDLA_SAMPLE_RATE;
    want.format   = AUDIO_S16SYS;
    want.channels = SDLA_CHANNELS;
    want.samples  = (Uint16)g_buf_samples;
    want.callback = NULL;                       /* push: SDL_QueueAudio */

    /* No format changes allowed: the mixer's 48 kHz s16 stereo is what the
     * queue takes, and SDL converts for the device if it has to. */
    g_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (g_dev == 0) {
        fprintf(stderr, "[SDL2] SDL_OpenAudioDevice failed: %s\n", SDL_GetError());
        if (g_audio_opened) { SDL_QuitSubSystem(SDL_INIT_AUDIO); g_audio_opened = 0; }
        return 0;
    }
    if (have.samples > 0 && have.samples != g_buf_samples) {
        fprintf(stderr, "[SDL2] device buffer is %d samples (asked %d)\n",
                have.samples, g_buf_samples);
        g_buf_samples = have.samples;
        /* The queue marks and the pacer's stall window assume buffers no
         * larger than the env limit. A driver that grants more is still
         * fed, against marks sized for the limit, and may underrun. */
        if (g_buf_samples > SDLA_BUF_SAMPLES_MAX)
            g_buf_samples = SDLA_BUF_SAMPLES_MAX;
    }

    /* The depth in time, now that the device's own buffer size is known. An
     * explicit RECOMP_AUDIO_BUF_COUNT wins: it is a deliberate override. */
    if (g_queue_ms > 0 && !env_named("RECOMP_AUDIO_BUF_COUNT")) {
        int frames = (g_queue_ms * SDLA_SAMPLE_RATE + 500) / 1000;
        int n      = (frames + g_buf_samples - 1) / g_buf_samples;

        if (n < SDLA_NUM_BUFS_MIN) n = SDLA_NUM_BUFS_MIN;
        if (n > SDLA_NUM_BUFS_MAX) n = SDLA_NUM_BUFS_MAX;
        g_num_bufs = n;
    }

    {
        /* What the device actually took. A HAL that hands back 44.1 kHz (or a
         * different format) makes SDL resample, which is a noise source of its
         * own and is invisible without this line. */
        int converts = have.freq != SDLA_SAMPLE_RATE
                    || have.format != AUDIO_S16SYS
                    || have.channels != SDLA_CHANNELS;
        const char *o = getenv("RECOMP_AUDIO_WAV_OUT");
        const char *secs = getenv("RECOMP_AUDIO_WAV_SECS");

        fprintf(stderr, "[SDL2] device: %s %d Hz, %d ch, fmt 0x%04X, %d-sample buffers%s\n",
                SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "?",
                have.freq, have.channels, (unsigned)have.format, have.samples,
                converts ? " (SDL converts)" : "");
        if (o && *o)
            out_open(o, secs ? atof(secs) : 0.0);
    }

    g_frames_written = 0;
    g_samples_queued = 0;
    g_dry = 0;
    g_initialized = 1;
    SDL_PauseAudioDevice(g_dev, 0);

    driver = SDL_GetCurrentAudioDriver();
    fprintf(stderr, "[SDL2] audio initialized: driver %s (%d Hz stereo 16-bit, %d x %d-sample buffers, %.1f ms queued max)%s\n",
            driver ? driver : "?", SDLA_SAMPLE_RATE, g_num_bufs, g_buf_samples,
            1000.0 * g_num_bufs * g_buf_samples / SDLA_SAMPLE_RATE,
            driver && !strcmp(driver, "dummy") ? " [silent: no device output]" : "");
    return 1;
}

void xa2_shutdown(void)
{
    if (g_dev) {
        SDL_PauseAudioDevice(g_dev, 1);
        SDL_ClearQueuedAudio(g_dev);
        SDL_CloseAudioDevice(g_dev);
        g_dev = 0;
    }
    out_close();
    if (g_audio_opened) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        g_audio_opened = 0;
    }
    if (g_initialized)
        fprintf(stderr, "[SDL2] shut down (%d periods written, %u underruns)\n",
                g_frames_written, g_underruns);
    g_initialized = 0;
}

int xa2_is_active(void)
{
    return g_initialized;
}

/* Hand one EP period to the queue. SDL copies the samples, so the caller's
 * buffer is free on return. Nothing is ever refused by depth: the queue is
 * unbounded and pacing by queue depth holds it at the marks. */
int xa2_submit_samples(const int16_t *samples, int num_samples)
{
    int queued;

    if (!g_initialized || !g_dev || num_samples <= 0) return 0;

    queued = (int)(SDL_GetQueuedAudioSize(g_dev) / (SDLA_CHANNELS * sizeof(int16_t)));

    if (g_servo == 1 && num_samples + 1 <= RS_MAX_FRAMES) {
        /* The target is the device's own buffer unless the run asked for a
         * deeper queue. The error moves the playback rate by at most 0.4%,
         * and the rate itself slews, so the pitch never jumps. */
        int    target = g_target_frames > 0 ? g_target_frames : g_buf_samples;
        int    span   = g_buf_samples * g_num_bufs;
        double err    = (double)(queued - target) / (double)(span > 0 ? span : 1);
        double want   = 1.0 + err * 4.0 * 0.001;
        int    total  = num_samples + 1;
        int    out    = 0;
        double p;

        if (want < 0.996) want = 0.996;
        if (want > 1.004) want = 1.004;
        g_rate += (want - g_rate) * 0.05;

        g_ext[0] = g_prev[0];
        g_ext[1] = g_prev[1];
        memcpy(g_ext + 2, samples, (size_t)num_samples * SDLA_CHANNELS * sizeof(int16_t));

        p = g_phase;
        while (p < total - 1 && out < RS_MAX_FRAMES) {
            int    i = (int)p;
            double f = p - i;
            g_rs[out * 2]     = (int16_t)(g_ext[i * 2]     * (1.0 - f) + g_ext[i * 2 + 2] * f);
            g_rs[out * 2 + 1] = (int16_t)(g_ext[i * 2 + 1] * (1.0 - f) + g_ext[i * 2 + 3] * f);
            out++;
            p += g_rate;
        }
        g_phase = p - (total - 1);
        if (g_phase < 0.0 || g_phase >= 1.0) g_phase = 0.0;
        g_prev[0] = samples[(num_samples - 1) * 2];
        g_prev[1] = samples[(num_samples - 1) * 2 + 1];

        samples     = g_rs;
        num_samples = out;
    }

    if (num_samples <= 0) return 0;
    out_write(samples, num_samples);
    if (SDL_QueueAudio(g_dev, samples,
                       (Uint32)num_samples * SDLA_CHANNELS * sizeof(int16_t)) != 0) {
        fprintf(stderr, "[SDL2] SDL_QueueAudio failed: %s\n", SDL_GetError());
        return 0;
    }
    g_frames_written++;
    g_samples_queued += (uint64_t)num_samples;
    return 1;
}

int xa2_get_buffer_size(void)
{
    return g_buf_samples;
}

int xa2_get_buffer_count(void)
{
    return g_num_bufs;
}

/* 0 while the servo is off or has not run; the rate it is resampling at
 * otherwise. The audio stats line reports it, so a device run says whether
 * the servo engaged at all. */
double xa2_servo_rate(void)
{
    return g_servo == 1 ? g_rate : 0.0;
}

/* Samples queued and not yet pulled by the device thread. The device holds
 * up to one more buffer in flight, which this does not count, the same way
 * XAudio2's BuffersQueued does not count the one playing. Also the underrun
 * detector: an empty queue after audio has started means the device's last
 * pull was short and padded with silence; counted once per dry spell and
 * reported at most once a second. A drain announced by xa2_expect_drain
 * (the frame thread pausing) is not one. */
int xa2_queued_samples(void)
{
    Uint32 bytes;

    if (!g_initialized || !g_dev) return 0;
    bytes = SDL_GetQueuedAudioSize(g_dev);
    if (bytes == 0 && g_frames_written > 0) {
        if (!g_dry) {
            int64_t now = now_ms();
            g_dry = 1;
            g_underruns++;
            if (now - g_underrun_logged_ms >= 1000) {
                g_underrun_logged_ms = now;
                fprintf(stderr, "[SDL2] underrun x%u\n", g_underruns);
            }
        }
    } else {
        g_dry = 0;
    }
    return (int)(bytes / (SDLA_CHANNELS * sizeof(int16_t)));
}

void xa2_expect_drain(void)
{
    g_dry = 1;
}

unsigned xa2_underruns(void)
{
    return g_underruns;
}

/* What the device thread has pulled off the queue; it pulls one device
 * buffer per callback, so this leads the speaker by up to one buffer. */
uint64_t xa2_samples_played(void)
{
    uint64_t queued;

    if (!g_initialized || !g_dev) return 0;
    queued = SDL_GetQueuedAudioSize(g_dev) / (SDLA_CHANNELS * sizeof(int16_t));
    return g_samples_queued > queued ? g_samples_queued - queued : 0;
}

#endif /* !_WIN32 */
