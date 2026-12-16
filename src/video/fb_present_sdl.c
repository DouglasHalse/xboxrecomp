/**
 * POSIX counterpart of fb_present.c: show the guest framebuffer in an SDL2
 * window. Same contract (RECOMP_FB_WINDOW, flip-time copy, BMP dump, snap
 * trigger, keyboard state), minus the D3D11 presenter.
 */
#include <stdint.h>

#if !defined(_WIN32)
#define _GNU_SOURCE
#include <SDL2/SDL.h>
#include "keyboard_sdl.h"     /* src/input: keys into the pad stand-in */
#include "ui_overlay.h"       /* the port's own screens, over the frame */
#if defined(__ANDROID__)
#include "touch_pad.h"        /* the on-screen controls */
#include "vk_present.h"       /* the renderer's swapchain present hooks */
#include <SDL2/SDL_syswm.h>
#include <android/native_window.h>
#endif
#include "video_player.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <time.h>
void xbox_FramebufferApplyGamma(uint32_t *px, size_t n);   /* fb_gamma.c */
#include <unistd.h>

extern ptrdiff_t xbox_GetMemoryOffset(void);

static volatile int  s_fb_running;
static uint32_t      s_fb_va, s_fb_pitch, s_fb_width = 640, s_fb_height = 480;
static uint32_t     *s_rgb;
static uint32_t     *s_present[2];
static volatile int  s_present_idx = -1;
static char          s_title[48] = "Xbox Recomp";
static volatile int  s_flips, s_frame_draws;

/* The window's client area in pixels (see fb_present.c). */
static volatile int s_client_w, s_client_h;

int xbox_FramebufferClientSize(int *w, int *h)
{
    int cw = __atomic_load_n(&s_client_w, __ATOMIC_RELAXED);
    int ch = __atomic_load_n(&s_client_h, __ATOMIC_RELAXED);
    if (cw <= 0 || ch <= 0)
        return 0;
    *w = cw; *h = ch;
    return 1;
}

void xbox_FramebufferWindowSet(uint32_t fb_va, uint32_t pitch)
{
    const char *pin = getenv("RECOMP_FB_VA");

    s_fb_va = pin ? (uint32_t)strtoul(pin, NULL, 0) : fb_va;
    if (pitch)
        s_fb_pitch = pitch;
}

static void fb_convert_row(const uint8_t *row, uint32_t *dst, uint32_t bpp)
{
    uint32_t x;

    if (bpp == 4) {
        memcpy(dst, row, (size_t)s_fb_width * 4);
    } else if (bpp == 2) {
        const uint16_t *p = (const uint16_t *)row;
        for (x = 0; x < s_fb_width; x++) {
            uint16_t v = p[x];
            uint32_t r = (uint32_t)((v >> 11) & 0x1F) * 255u / 31u;
            uint32_t g = (uint32_t)((v >>  5) & 0x3F) * 255u / 63u;
            uint32_t b = (uint32_t)( v        & 0x1F) * 255u / 31u;
            dst[x] = (r << 16) | (g << 8) | b;
        }
    } else {
        memset(dst, 0, (size_t)s_fb_width * 4);
    }
}

/* A GPU backend's own full-resolution frame (Vulkan, RECOMP_RES): shown
 * instead of the guest surface while it keeps coming.
 *
 * Triple buffer, as fb_present.c: the publisher (the renderer's flip thread)
 * fills the back buffer -- applying the gamma ramp while it copies -- and
 * swaps it with the middle one; the window loop swaps the middle one to the
 * front when it is new and only uploads it. The window thread used to copy
 * the whole frame under the lock the flip thread needs and run the gamma ramp
 * over every pixel itself: at 2880x2160 that was most of a frame's time on
 * the macOS main thread, and frames reached the screen unevenly. */
static pthread_mutex_t s_hi_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t *s_hb[3];          /* back / middle / front by s_hb_role */
static int       s_hb_back = 0, s_hb_mid = 1, s_hb_front = 2;
static uint32_t  s_hi_w, s_hi_h;   /* size of the current s_hb set */
static uint32_t *s_hb_old[3];      /* the previous set, freed at the next resize */
static int       s_hi_new;
static double    s_hi_at;
static volatile int s_flip_gap_max_us;

static double now_ms(void);
void xbox_FramebufferGammaCopy(uint32_t *dst, const uint32_t *src, size_t n);   /* fb_gamma.c */

void xbox_FramebufferPublishImage(const uint32_t *px, uint32_t w, uint32_t h)
{
    uint32_t *dst;
    int i;

    if (!px || !w || !h)
        return;
    pthread_mutex_lock(&s_hi_lock);
    if (w != s_hi_w || h != s_hi_h || !s_hb[0]) {
        /* The window thread may still be uploading from the old front
         * buffer: keep that set until the next resize. */
        for (i = 0; i < 3; i++) {
            free(s_hb_old[i]);
            s_hb_old[i] = s_hb[i];
            s_hb[i] = (uint32_t *)malloc((size_t)w * h * 4);
        }
        if (!s_hb[0] || !s_hb[1] || !s_hb[2]) {
            for (i = 0; i < 3; i++) { free(s_hb[i]); s_hb[i] = NULL; }
            s_hi_w = s_hi_h = 0;
            pthread_mutex_unlock(&s_hi_lock);
            return;
        }
        s_hi_w = w; s_hi_h = h;
        s_hi_new = 0;
    }
    dst = s_hb[s_hb_back];
    pthread_mutex_unlock(&s_hi_lock);

    xbox_FramebufferGammaCopy(dst, px, (size_t)w * h);   /* back buffer: ours alone */

    pthread_mutex_lock(&s_hi_lock);
    if (s_hb[s_hb_back] == dst) {      /* not resized meanwhile */
        int t = s_hb_back; s_hb_back = s_hb_mid; s_hb_mid = t;
        s_hi_new = 1;
        s_hi_at = now_ms();
    }
    pthread_mutex_unlock(&s_hi_lock);
}

/* Called by the pushbuffer executor when the title flips. */

void xbox_FramebufferWindowPresent(uint32_t fb_va, uint32_t pitch)
{
    const uint8_t *src;
    int next;
    uint32_t bpp, y;

    if (!s_fb_running || !fb_va || !pitch)
        return;
    if (getenv("RECOMP_FB_VA"))
        return;
    next = (s_present_idx == 0) ? 1 : 0;
    if (!s_present[next]) {
        s_present[next] = (uint32_t *)calloc((size_t)s_fb_width * s_fb_height, 4);
        if (!s_present[next])
            return;
    }
    bpp = pitch / s_fb_width;
    src = (const uint8_t *)((uintptr_t)fb_va + xbox_GetMemoryOffset());
    for (y = 0; y < s_fb_height; y++)
        fb_convert_row(src + (size_t)y * pitch,
                       s_present[next] + (size_t)y * s_fb_width, bpp);
    __atomic_store_n(&s_present_idx, next, __ATOMIC_RELEASE);
}

void xbox_FramebufferWindowSetTitle(const uint16_t *name, int max_chars)
{
    int i;

    for (i = 0; i < max_chars && i < 47 && name[i]; i++)
        s_title[i] = (char)name[i];
    if (i)
        s_title[i] = 0;
}

static double now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

/* RECOMP_FRAME_STATS=1: [FRAMES] line once a second, as on Windows. */
void xbox_FramebufferWindowFrameStats(uint32_t draws)
{
    static int on = -1;
    static double last, window, dt[2048];
    static int n;
    double t;

    __atomic_fetch_add(&s_flips, 1, __ATOMIC_RELAXED);
    s_frame_draws = (int)draws;
    {
        /* The longest gap between two flips, for the FPS overlay's MAX. */
        static double prev;
        double tn = now_ms();
        if (prev) {
            int gap = (int)((tn - prev) * 1000.0);
            if (gap > __atomic_load_n(&s_flip_gap_max_us, __ATOMIC_RELAXED))
                __atomic_store_n(&s_flip_gap_max_us, gap, __ATOMIC_RELAXED);
        }
        prev = tn;
    }
    if (on < 0) {
        const char *e = getenv("RECOMP_FRAME_STATS");
        on = e && *e && *e != '0';
    }
    if (!on)
        return;
    t = now_ms();
    if (last && n < (int)(sizeof dt / sizeof dt[0]))
        dt[n++] = t - last;
    last = t;
    if (!window)
        window = t;
    if (t - window >= 1000.0 && n) {
        double secs = (t - window) / 1000.0;
        qsort(dt, (size_t)n, sizeof dt[0], cmp_double);
        fprintf(stderr, "[FRAMES] n %d fps %.1f p50 %.1f p99 %.1f max %.1f ms draws %u\n",
                n, n / secs, dt[n / 2],
                dt[(n * 99) / 100 < n ? (n * 99) / 100 : n - 1], dt[n - 1], draws);
        n = 0;
        window = t;
    }
}

/* Keys are recorded in src/input's key table (keyboard.c) by
 * xbox_InputSdlEvent, called for every event below. */

/* The SDL window here shows the surface as the renderer published it. */
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }

/* Upstream's macOS shape (window on the main thread, guest on a pthread) is
 * not used by this window, which runs its own thread: the guest stays on
 * the calling thread. */
int xbox_HostWindowMain(int (*guest_main)(void))
{
    return guest_main();
}

/* SDL keycode -> Windows virtual-key code, for the keyboard pad stand-in. */
static int sdl_to_vk(SDL_Keycode k)
{
    if (k >= 'a' && k <= 'z') return k - 'a' + 0x41;
    if (k >= '0' && k <= '9') return k;
    if (k >= SDLK_F1 && k <= SDLK_F12) return 0x70 + (k - SDLK_F1);
    if (k >= SDLK_KP_1 && k <= SDLK_KP_9) return 0x61 + (k - SDLK_KP_1);
    switch (k) {
    case SDLK_KP_0: return 0x60;
    case SDLK_RETURN: return 0x0D;   case SDLK_ESCAPE: return 0x1B;
    case SDLK_SPACE: return 0x20;    case SDLK_TAB: return 0x09;
    case SDLK_BACKSPACE: return 0x08;
    case SDLK_LEFT: return 0x25;     case SDLK_UP: return 0x26;
    case SDLK_RIGHT: return 0x27;    case SDLK_DOWN: return 0x28;
    case SDLK_LSHIFT: case SDLK_RSHIFT: return 0x10;
    case SDLK_LCTRL: case SDLK_RCTRL: return 0x11;
    case SDLK_LALT: case SDLK_RALT: return 0x12;
    case SDLK_COMMA: return 0xBC;    case SDLK_PERIOD: return 0xBE;
    case SDLK_MINUS: return 0xBD;    case SDLK_EQUALS: return 0xBB;
    case SDLK_DELETE: return 0x2E;   case SDLK_HOME: return 0x24;
    case SDLK_END: return 0x23;      case SDLK_PAGEUP: return 0x21;
    case SDLK_PAGEDOWN: return 0x22; case SDLK_INSERT: return 0x2D;
    default: return 0;
    }
}

static int s_dump_quiet;

/* px: w*h pixels, 0xAARRGGBB, top row first. */
static int write_bmp(const char *path, const uint32_t *px, uint32_t w, uint32_t h)
{
    FILE *f;
    uint32_t row = ((w * 3u) + 3u) & ~3u;
    uint32_t img = row * h, total = 54u + img, y, x;
    uint8_t hdr[54], *line;

    f = fopen(path, "wb");
    if (!f)
        return -1;
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B'; hdr[1] = 'M';
    memcpy(hdr + 2, &total, 4);
    hdr[10] = 54; hdr[14] = 40;
    memcpy(hdr + 18, &w, 4);
    memcpy(hdr + 22, &h, 4);
    hdr[26] = 1; hdr[28] = 24;
    memcpy(hdr + 34, &img, 4);
    fwrite(hdr, 1, sizeof(hdr), f);
    line = (uint8_t *)calloc(1, row);
    for (y = 0; y < h; y++) {
        const uint32_t *src = px + (size_t)(h - 1 - y) * w;
        for (x = 0; x < w; x++) {
            line[x * 3 + 0] = (uint8_t)(src[x] & 0xFF);
            line[x * 3 + 1] = (uint8_t)((src[x] >> 8) & 0xFF);
            line[x * 3 + 2] = (uint8_t)((src[x] >> 16) & 0xFF);
        }
        fwrite(line, 1, row, f);
    }
    free(line);
    fclose(f);
    return 0;
}

int xbox_FramebufferDumpBmp(const char *path)
{
    if (!s_rgb || !s_fb_va)
        return -1;
    if (write_bmp(path, s_rgb, s_fb_width, s_fb_height))
        return -1;
    if (!s_dump_quiet)
        fprintf(stderr, "  [FBWIN] wrote %s (%ux%u from 0x%08X)\n",
                path, s_fb_width, s_fb_height, s_fb_va);
    return 0;
}

/* RECOMP_SNAP_TRIGGER=<file>: when it appears, dump the shown frame to the BMP
 * path it contains and delete it. hi: the GPU backend's full-resolution frame
 * when that is what the window shows (s_rgb is not updated then). */
static void snap_trigger_poll(const uint32_t *hi, uint32_t hi_w, uint32_t hi_h)
{
    (void)hi; (void)hi_w; (void)hi_h;   /* the published frame (s_hi) is used */
    static int checked;
    static const char *trig;
    FILE *f;
    char path[1024];
    size_t n;

    if (!checked) {
        checked = 1;
        trig = getenv("RECOMP_SNAP_TRIGGER");
    }
    if (!trig || access(trig, F_OK) != 0)
        return;
    f = fopen(trig, "rb");
    if (!f)
        return;
    n = fread(path, 1, sizeof path - 1, f);
    fclose(f);
    while (n && (path[n - 1] == '\n' || path[n - 1] == '\r' || path[n - 1] == ' '))
        n--;
    path[n] = 0;
    unlink(trig);
    if (!n)
        return;
    xbox_FramebufferSnapshot(path);
}

void xbox_FramebufferSnapshot(const char *path)
{
    /* The image the window shows: a renderer's published frame (Vulkan, at
     * the internal resolution and in widescreen) when there is a current
     * one, else the guest framebuffer, which that renderer leaves unused. */
    pthread_mutex_lock(&s_hi_lock);
    if (s_hb[0] && s_hi_at && now_ms() - s_hi_at < 250.0) {
        /* the latest complete frame, as shown (gamma applied) */
        write_bmp(path, s_hb[s_hb_mid], s_hi_w, s_hi_h);
        pthread_mutex_unlock(&s_hi_lock);
        return;
    }
    pthread_mutex_unlock(&s_hi_lock);
    s_dump_quiet = 1;
    xbox_FramebufferDumpBmp(path);
    s_dump_quiet = 0;
}

/* Borderless fullscreen (SDL_WINDOW_FULLSCREEN_DESKTOP): F11 or Alt+Enter in
 * the window, RECOMP_FULLSCREEN=1 at start, xbox_FramebufferSetFullscreen
 * from any thread (applied by the window thread). From SSX3-recomp PR #29. */
static volatile int s_fullscreen, s_fs_request = -1;

static void fb_set_fullscreen(SDL_Window *win, int on)
{
    if (SDL_SetWindowFullscreen(win, on ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0) != 0) {
        fprintf(stderr, "  [FBWIN] fullscreen toggle failed: %s\n", SDL_GetError());
        return;
    }
    s_fullscreen = on;
    fprintf(stderr, "  [FBWIN] fullscreen %s\n", on ? "on" : "off");
}

/* ---- FPS overlay (F3) and on-screen messages, as fb_present.c ---------- */
static volatile int s_overlay = -1;
static char s_overlay_text[48];
static char s_osd_text[64];
static volatile double s_osd_until;

static int fps_overlay_on(void)
{
    if (s_overlay < 0) {
        const char *e = getenv("RECOMP_FPS_OVERLAY");
        s_overlay = e && *e && *e != '0';
    }
    return s_overlay > 0;
}

/* 5x7 glyphs, one byte per row, bit 4 = leftmost column. */
static const unsigned char *glyph(char ch)
{
    static const unsigned char g_digits[10][7] = {
        {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},
        {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}, {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E},
        {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},
        {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, {0x1F,0x01,0x02,0x04,0x08,0x08,0x08},
        {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}};
    static const struct { char c; unsigned char rows[7]; } g_letters[] = {
        {'A', {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}}, {'B', {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}},
        {'C', {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}}, {'D', {0x1E,0x11,0x11,0x11,0x11,0x11,0x1E}},
        {'E', {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}}, {'F', {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}},
        {'G', {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}}, {'H', {0x11,0x11,0x11,0x1F,0x11,0x11,0x11}},
        {'I', {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}}, {'J', {0x07,0x02,0x02,0x02,0x02,0x12,0x0C}},
        {'K', {0x11,0x12,0x14,0x18,0x14,0x12,0x11}}, {'L', {0x10,0x10,0x10,0x10,0x10,0x10,0x1F}},
        {'M', {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}}, {'N', {0x11,0x19,0x15,0x13,0x11,0x11,0x11}},
        {'O', {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}}, {'P', {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}},
        {'Q', {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}}, {'R', {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}},
        {'S', {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}}, {'T', {0x1F,0x04,0x04,0x04,0x04,0x04,0x04}},
        {'U', {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}}, {'V', {0x11,0x11,0x11,0x11,0x11,0x0A,0x04}},
        {'W', {0x11,0x11,0x11,0x15,0x15,0x15,0x0A}}, {'X', {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}},
        {'Y', {0x11,0x11,0x0A,0x04,0x04,0x04,0x04}}, {'Z', {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}},
        {'.', {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}}, {':', {0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00}},
        {'-', {0x00,0x00,0x00,0x1F,0x00,0x00,0x00}}, {'/', {0x01,0x01,0x02,0x04,0x08,0x10,0x10}},
        {'(', {0x02,0x04,0x08,0x08,0x08,0x04,0x02}}, {')', {0x08,0x04,0x02,0x02,0x02,0x04,0x08}},
        {'%', {0x18,0x19,0x02,0x04,0x08,0x13,0x03}}};
    size_t i;
    if (ch >= '0' && ch <= '9')
        return g_digits[ch - '0'];
    if (ch >= 'a' && ch <= 'z')
        ch = (char)(ch - 'a' + 'A');
    for (i = 0; i < sizeof g_letters / sizeof g_letters[0]; i++)
        if (g_letters[i].c == ch)
            return g_letters[i].rows;
    return NULL;                        /* space */
}

/* One line of text in a darkened box at (x0, y0), sc pixels per font pixel. */
static void overlay_line(uint32_t *px, uint32_t w, uint32_t h, const char *text, int x0, int y0, int sc)
{
    int len = (int)strlen(text), i, bw, bh, x, y;
    if (!len)
        return;
    bw = (len * 6 + 2) * sc; bh = 10 * sc;
    if (x0 + bw > (int)w) bw = (int)w - x0;
    for (y = y0; y < y0 + bh && y < (int)h; y++)
        for (x = x0; x < x0 + bw; x++) {
            uint32_t p = px[(size_t)y * w + x];
            uint32_t q = (p & 0xFF000000u) | ((p >> 2) & 0x3F3F3F);
            /* an empty (transparent) canvas pixel has no colour to darken:
             * the box is a quarter-black overlay there */
            if (!q) q = 0x40000000u;
            px[(size_t)y * w + x] = q;
        }
    for (i = 0; i < len; i++) {
        const unsigned char *g = glyph(text[i]);
        int r, cx, gx = x0 + (i * 6 + 1) * sc, gy = y0 + sc + sc / 2;
        if (!g)
            continue;
        for (r = 0; r < 7; r++)
            for (cx = 0; cx < 5; cx++)
                if (g[r] & (0x10 >> cx))
                    for (y = gy + r * sc; y < gy + (r + 1) * sc && y < (int)h; y++)
                        for (x = gx + cx * sc; x < gx + (cx + 1) * sc && x < (int)w; x++)
                            px[(size_t)y * w + x] = 0xFFFFFFFFu;
    }
}

/* Draws the overlay into a frame about to be uploaded. Returns 1 if it drew. */
static int overlay_draw(uint32_t *px, uint32_t w, uint32_t h)
{
    char text[64];
    int sc = (int)(h / 240u), y0, drew = 0;
    if (!px || w < 64 || h < 32)
        return 0;
    if (sc < 2) sc = 2;
    y0 = sc * 3;
    if (fps_overlay_on()) {
        memcpy(text, s_overlay_text, sizeof s_overlay_text);
        text[sizeof s_overlay_text - 1] = 0;
        overlay_line(px, w, h, text, sc * 3, y0, sc);
        y0 += 11 * sc;
        drew = 1;
    }
    if (now_ms() < s_osd_until) {
        memcpy(text, s_osd_text, sizeof text);
        text[sizeof text - 1] = 0;
        overlay_line(px, w, h, text, sc * 3, y0, sc);
        drew = 1;
    }
    return drew;
}

#if defined(__ANDROID__)
/* ---- Vulkan present handshake and step (see vk_present.h) -------------- */
static pthread_mutex_t s_pm_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_pm_cond = PTHREAD_COND_INITIALIZER;
static int  s_pm_ready;            /* the window's native handle is published */
static int  s_pm_mode = -1;        /* -1 undecided, 0 SDL renderer, 1 Vulkan present */
static void *s_pm_win;             /* the SDL window's ANativeWindow* (NULL: no surface) */
static int  s_pm_w, s_pm_h;        /* its pixel size */

void xbox_FramebufferPresentMode(int vk)
{
    pthread_mutex_lock(&s_pm_lock);
    s_pm_mode = vk ? 1 : 0;
    pthread_cond_broadcast(&s_pm_cond);
    pthread_mutex_unlock(&s_pm_lock);
}

/* The renderer (game thread) waits for the window here at boot. */
void *xbox_FramebufferWindowWait(int *w, int *h, int timeout_ms)
{
    struct timespec ts;
    void *win = NULL;

    pthread_mutex_lock(&s_pm_lock);
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    while (!s_pm_ready)
        if (pthread_cond_timedwait(&s_pm_cond, &s_pm_lock, &ts) != 0)
            break;
    if (s_pm_ready) {
        win = s_pm_win;
        if (w) *w = s_pm_w;
        if (h) *h = s_pm_h;
    }
    pthread_mutex_unlock(&s_pm_lock);
    return win;
}

/* The window's current ANativeWindow* and pixel size (any thread; NULL while
 * the surface is destroyed). */
void *xbox_FramebufferNativeWindow(int *w, int *h)
{
    void *win = __atomic_load_n(&s_pm_win, __ATOMIC_ACQUIRE);
    if (w) *w = __atomic_load_n(&s_pm_w, __ATOMIC_RELAXED);
    if (h) *h = __atomic_load_n(&s_pm_h, __ATOMIC_RELAXED);
    return win;
}

/* The window's native handle and pixel size now; tells the renderer when they
 * changed (resume, rotation, background). */
static void vk_sync_window(SDL_Window *win, int *w, int *h)
{
    SDL_SysWMinfo wm;
    void *anw = NULL;
    int pw = 0, ph = 0;

    SDL_VERSION(&wm.version);
    if (SDL_GetWindowWMInfo(win, &wm)) {
        anw = wm.info.android.window;
        if (anw) {
            pw = ANativeWindow_getWidth((ANativeWindow *)anw);
            ph = ANativeWindow_getHeight((ANativeWindow *)anw);
        }
    }
    if (pw <= 0 || ph <= 0)
        SDL_GetWindowSize(win, &pw, &ph);
    if (anw != __atomic_load_n(&s_pm_win, __ATOMIC_RELAXED)
        || pw != __atomic_load_n(&s_pm_w, __ATOMIC_RELAXED)
        || ph != __atomic_load_n(&s_pm_h, __ATOMIC_RELAXED)) {
        __atomic_store_n(&s_pm_win, anw, __ATOMIC_RELEASE);
        __atomic_store_n(&s_pm_w, pw, __ATOMIC_RELAXED);
        __atomic_store_n(&s_pm_h, ph, __ATOMIC_RELAXED);
        if (anw)
            touch_pad_set_window_size(pw, ph);
        if (xbox_vk_present && xbox_vk_present->window)
            xbox_vk_present->window(anw, pw, ph);
    }
    if (w) *w = pw;
    if (h) *h = ph;
}

/* One pass of the Vulkan-present loop: the touch pad geometry and the CPU
 * overlays (FPS text, on-screen message, port screens) are handed to the
 * renderer whenever they changed. */
static void vk_step_overlays(SDL_Window *win, int ui_event)
{
    static int disc_sent, pad_up, ui_up, first = 1;
    static double ui_t0;
    static char last_text[64];
    static uint32_t *cv;
    static int cv_w, cv_h;
    static unsigned long tp_rev;
    const XbVkOvlVert *tv = NULL, *sv = NULL;
    int nt = 0, ns = 0, pw = 0, ph = 0, fw = 0, fh = 0, want_ui, post = 0;
    double now = now_ms();

    vk_sync_window(win, &pw, &ph);
    if (!xbox_vk_present)
        return;
    if (!disc_sent && xbox_vk_present->overlay_tex) {
        int dw = 0, dh = 0;
        const uint32_t *dp = touch_pad_disc_pixels(&dw, &dh);
        if (dp)
            xbox_vk_present->overlay_tex(dp, dw, dh);
        disc_sent = 1;
    }
    /* touch pad: post when its geometry changed */
    if (touch_pad_collect(pw, ph, (const void **)&tv, &nt, (const void **)&sv, &ns)) {
        unsigned long hsh = 1469598103934665603ull;
        int i;
        const float *f = (const float *)tv;
        for (i = 0; i < nt * 8; i++) { hsh ^= (unsigned)(f[i] * 1000.0f); hsh *= 1099511628211ull; }
        f = (const float *)sv;
        for (i = 0; i < ns * 8; i++) { hsh ^= (unsigned)(f[i] * 1000.0f); hsh *= 1099511628211ull; }
        if (!pad_up || hsh != tp_rev) { pad_up = 1; tp_rev = hsh; post = 1; }
    } else if (pad_up) {
        pad_up = 0;
        post = 1;
    }
    /* CPU overlays: FPS text, on-screen message, port screens */
    want_ui = xbox_UiBlocksInput() || fps_overlay_on() || now < s_osd_until;
    if (want_ui) {
        if (!ui_up || ui_event || strncmp(last_text, s_overlay_text, sizeof last_text - 1)
            || now - ui_t0 >= 500.0) {
            if (xbox_vk_present->frame_size)
                xbox_vk_present->frame_size(&fw, &fh);
            if (fw > 0 && fh > 0) {
                if (cv_w != fw || cv_h != fh) {
                    free(cv);
                    cv = (uint32_t *)calloc((size_t)fw * (size_t)fh, 4);
                    cv_w = fw; cv_h = fh;
                }
                if (cv) {
                    size_t i, n = (size_t)fw * (size_t)fh;
                    memset(cv, 0, n * 4);
                    overlay_draw(cv, (uint32_t)fw, (uint32_t)fh);
                    xbox_UiDraw(cv, (uint32_t)fw, (uint32_t)fh);
                    /* the drawing writes 0x00RRGGBB on the empty canvas: what
                     * was drawn is opaque unless it set an alpha itself */
                    for (i = 0; i < n; i++)
                        if (cv[i] && (cv[i] & 0xFF000000u) == 0)
                            cv[i] |= 0xFF000000u;
                    ui_up = 1;
                    post = 1;
                }
            }
            strncpy(last_text, s_overlay_text, sizeof last_text - 1);
            last_text[sizeof last_text - 1] = 0;
            ui_t0 = now;
        }
    } else if (ui_up) {
        ui_up = 0;
        post = 1;
    }
    if (post || first) {
        first = 0;
        xbox_vk_present->overlays(pad_up ? tv : NULL, pad_up ? nt : 0,
                                  pad_up ? sv : NULL, pad_up ? ns : 0,
                                  ui_up ? cv : NULL, ui_up ? cv_w : 0, ui_up ? cv_h : 0);
    }
}
#endif

static void *fb_thread(void *unused)
{
    SDL_Window *win;
    SDL_Renderer *ren;
    SDL_Texture *tex, *hi_tex = NULL;
    uint32_t hi_w = 0, hi_h = 0;
    double t0 = 0;
    int f0 = 0, shown_new = 0;
    int vk_mode = 0;
#if defined(__ANDROID__)
    Uint32 wflags = SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI;
    {
        /* A Vulkan window: SDL's Android window makes an EGL surface by
         * default, and vkCreateAndroidSurfaceKHR on the same ANativeWindow
         * then fails with VK_ERROR_NATIVE_WINDOW_IN_USE_KHR. The port's
         * renderer takes the window as Vulkan, so ask for one (the SDL
         * renderer path makes its own GL surface on the window below). */
        const char *gpu = getenv("RECOMP_GPU");
        const char *pr = getenv("RECOMP_VK_PRESENT");
        extern const XbVkPresent *xbox_vk_present;
        if ((!gpu || (strcmp(gpu, "sw") && strcmp(gpu, "0"))) && xbox_vk_present != NULL
            && (!pr || strcmp(pr, "0")))
            wflags |= SDL_WINDOW_VULKAN;
    }
#endif

    (void)unused;
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        fprintf(stderr, "  [FBWIN] SDL video init failed: %s\n", SDL_GetError());
        s_fb_running = 0;
        return NULL;
    }
    {
        /* As fb_present.c: the frame times the internal resolution's scale
         * (RECOMP_RES) in the renderer's frame shape (RECOMP_ASPECT), made
         * smaller until it fits the display's usable area, centred. Sizes
         * here are in points; HiDPI gives the full pixel resolution on a
         * Retina display (the window used to open at 640x480 points and be
         * scaled up by the compositor -- blurry). */
        const char *res = getenv("RECOMP_RES"), *asp = getenv("RECOMP_ASPECT");
        double rv = res ? atof(res) : 0, aspect = 4.0 / 3.0, scale = 2.0, pts;
        float ddpi = 0, hdpi = 0, vdpi = 0;
        SDL_Rect usable = {0, 0, 1280, 800};
        int ww, wh;
        if (asp && atof(asp) > 4.0 / 3.0 + 0.01)
            aspect = atof(asp);
        if (rv >= 240) scale = rv / 480.0;
        else if (rv >= 1.0 && rv <= 8.0) scale = rv;
        SDL_GetDisplayUsableBounds(0, &usable);
        /* Points per pixel: about 2 on a Retina display. */
        pts = 1.0;
#if defined(__APPLE__)
        if (SDL_GetDisplayDPI(0, &ddpi, &hdpi, &vdpi) == 0 && hdpi > 150.0f)
            pts = 0.5;
#else
        (void)ddpi; (void)hdpi; (void)vdpi;
#endif
        for (;; scale -= 0.25) {
            double s = scale > 1.0 ? scale : 1.0;
            wh = (int)(s_fb_height * s * pts + 0.5);
            ww = (int)(wh * aspect + 0.5);
            if (scale <= 1.0 || (ww <= usable.w * 95 / 100 && wh <= usable.h * 95 / 100))
                break;
        }
        win = SDL_CreateWindow("Xbox Recomp - Framebuffer",
                               usable.x + (usable.w - ww) / 2, usable.y + (usable.h - wh) / 2,
                               ww, wh,
#if defined(__ANDROID__)
                               /* SDL's Android window makes an EGL surface by default,
                                * which then refuses vkCreateAndroidSurfaceKHR
                                * (VK_ERROR_NATIVE_WINDOW_IN_USE_KHR): a Vulkan window it
                                * leaves alone. */
                               wflags);
#else
                               SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
#endif
    }
#if defined(__ANDROID__)
    if (win) {
        /* Publish the window and let the renderer decide: Vulkan present (no
         * SDL_Renderer is made; the swapchain draws on this window) or the
         * SDL renderer path. The decision is made at boot by the game thread
         * (vkr_backend_install); wait for it so a build without Vulkan still
         * comes up. */
        SDL_SysWMinfo wm;
        int pw = 0, ph = 0;
        SDL_VERSION(&wm.version);
        pthread_mutex_lock(&s_pm_lock);
        if (SDL_GetWindowWMInfo(win, &wm)) {
            s_pm_win = wm.info.android.window;
            if (s_pm_win) {
                pw = ANativeWindow_getWidth((ANativeWindow *)s_pm_win);
                ph = ANativeWindow_getHeight((ANativeWindow *)s_pm_win);
            }
        }
        if (pw <= 0 || ph <= 0)
            SDL_GetWindowSize(win, &pw, &ph);
        s_pm_w = pw; s_pm_h = ph;
        s_pm_ready = 1;
        pthread_cond_broadcast(&s_pm_cond);
        {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 20;
            while (s_pm_mode < 0)
                if (pthread_cond_timedwait(&s_pm_cond, &s_pm_lock, &ts) != 0)
                    break;
            if (s_pm_mode < 0)
                s_pm_mode = 0;
        }
        vk_mode = (s_pm_mode == 1 && xbox_vk_present != NULL);
        pthread_mutex_unlock(&s_pm_lock);
        fprintf(stderr, "  [FBWIN] present: %s\n", vk_mode ? "vulkan swapchain" : "SDL renderer");
    }
#else
    vk_mode = 0;
#endif
    if (!vk_mode) {
        ren = win ? SDL_CreateRenderer(win, -1, SDL_RENDERER_PRESENTVSYNC) : NULL;
        tex = ren ? SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
                                      SDL_TEXTUREACCESS_STREAMING,
                                      (int)s_fb_width, (int)s_fb_height) : NULL;
        if (!tex) {
            fprintf(stderr, "  [FBWIN] window setup failed: %s\n", SDL_GetError());
            s_fb_running = 0;
            return NULL;
        }
        SDL_RenderSetLogicalSize(ren, (int)s_fb_width, (int)s_fb_height);
    } else {
        ren = NULL;
        tex = NULL;
    }
#if defined(__ANDROID__)
    touch_pad_init();
#endif
    s_rgb = (uint32_t *)calloc((size_t)s_fb_width * s_fb_height, 4);
    {
        int ww, wh, pw, ph;
        SDL_GetWindowSize(win, &ww, &wh);
#if defined(__ANDROID__)
        if (vk_mode) {
            pw = __atomic_load_n(&s_pm_w, __ATOMIC_RELAXED);
            ph = __atomic_load_n(&s_pm_h, __ATOMIC_RELAXED);
        } else
#endif
            SDL_GetRendererOutputSize(ren, &pw, &ph);
        fprintf(stderr, "  [FBWIN] framebuffer window open (%dx%d points, %dx%d pixels)\n",
                ww, wh, pw, ph);
    }
    {
        const char *fs = getenv("RECOMP_FULLSCREEN");
        if (fs && *fs && *fs != '0')
            fb_set_fullscreen(win, 1);
    }

    while (s_fb_running) {
        SDL_Event e;
        int idx;
        int ui_ev = 0;

        if (s_fs_request >= 0) {
            int want = s_fs_request;
            s_fs_request = -1;
            if (want != s_fullscreen)
                fb_set_fullscreen(win, want);
        }
        while (SDL_PollEvent(&e)) {
            int ui_ate_touch = 0;

            if (e.type == SDL_KEYDOWN || e.type == SDL_KEYUP
                || e.type == SDL_FINGERDOWN || e.type == SDL_FINGERMOTION
                || e.type == SDL_FINGERUP)
                ui_ev = 1;
            if (e.type == SDL_QUIT) {
                /* Window close, Cmd+Q, and SDL turns SIGINT/SIGTERM into this
                 * too. Closing only the window left the game running and the
                 * next flip reopened it. Like fb_present.c, let the title's
                 * exit hook end the session first (log pump drained, session
                 * summary written). */
                extern void xbox_BeforeExit(void);
                xbox_BeforeExit();
                fflush(NULL);
                _exit(0);
            }
            xbox_InputSdlEvent(&e);           /* keys, mouse buttons, focus */
            if (e.type == SDL_FINGERDOWN || e.type == SDL_FINGERUP ||
                e.type == SDL_FINGERMOTION) {
                int ww = 0, wh = 0;

                /* tfinger is normalised to the window, and a port screen
                 * works in its pixels. */
                SDL_GetWindowSize(win, &ww, &wh);
                if (ww > 0 && wh > 0 &&
                    xbox_UiTouch(e.tfinger.x * (float)ww, e.tfinger.y * (float)wh,
                                 e.type == SDL_FINGERDOWN ? 0
                                 : e.type == SDL_FINGERUP ? 2 : 1))
                    ui_ate_touch = 1;
            }
            if (e.type == SDL_KEYDOWN && !e.key.repeat
                && (e.key.keysym.sym == SDLK_F11
                    || ((e.key.keysym.mod & KMOD_ALT) && (e.key.keysym.sym == SDLK_RETURN
                                                          || e.key.keysym.sym == SDLK_KP_ENTER))
                    || (e.key.keysym.sym == SDLK_f && (e.key.keysym.mod & KMOD_GUI)
                                                   && (e.key.keysym.mod & KMOD_CTRL)))) {
                fb_set_fullscreen(win, !s_fullscreen);   /* not a key for the game */
                continue;
            }
            if (e.type == SDL_KEYDOWN && !e.key.repeat && e.key.keysym.sym == SDLK_F3) {
                s_overlay = !fps_overlay_on();
                continue;
            }
            if (e.type == SDL_KEYDOWN || e.type == SDL_KEYUP) {
                int vk = sdl_to_vk(e.key.keysym.sym);

                if (!(vk && xbox_UiKey(vk, e.type == SDL_KEYDOWN))) {
                    /* RECOMP_KEY_TRACE: each key as it arrives, as in fb_present.c,
                     * with SDL's name for it -- tells "never reached the window"
                     * (a desktop shortcut or media key) from "arrived unmapped". */
                    static int trace = -1, n;
                    if (trace < 0)
                        trace = getenv("RECOMP_KEY_TRACE") != NULL;
                    if (trace && e.type == SDL_KEYDOWN && !e.key.repeat && n++ < 200) {
                        fprintf(stderr, "  [KEY] down %s (sym 0x%X) vk=0x%02X\n",
                                SDL_GetKeyName(e.key.keysym.sym), (unsigned)e.key.keysym.sym, vk);
                        fflush(stderr);
                    }
                }
            } else if (e.type == SDL_WINDOWEVENT &&
                       e.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
                fprintf(stderr, "[FBWIN] focus lost\n");
            } else if (e.type == SDL_WINDOWEVENT &&
                       e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED) {
                fprintf(stderr, "[FBWIN] focus gained\n");
            }
#if defined(__ANDROID__)
            /* Every event, not only the fingers: the pad in AUTO decides by
             * which input the player used last, and with a controller in hand
             * that is the controller's events, which never came this way. A
             * touch a port screen has taken is still left out, so a tap on one
             * of its buttons cannot grab a stick. */
            if (!ui_ate_touch)
                touch_pad_event(&e, ren);
#endif
        }
        if (!(SDL_GetWindowFlags(win) & SDL_WINDOW_MINIMIZED)) {
            int cw, ch;
            SDL_GetWindowSize(win, &cw, &ch);
            __atomic_store_n(&s_client_w, cw, __ATOMIC_RELAXED);
            __atomic_store_n(&s_client_h, ch, __ATOMIC_RELAXED);
        }
#if defined(__ANDROID__)
        if (vk_mode) {
            static int lastf;
            int cur;
            vk_step_overlays(win, ui_ev);
            cur = (int)xbox_vk_present->frames();
            shown_new += cur - lastf;
            lastf = cur;
            __atomic_store_n(&s_flips, cur, __ATOMIC_RELAXED);
            SDL_Delay(2);
            goto shown;
        }
#endif
        pthread_mutex_lock(&s_hi_lock);
        if (s_hb[0] && s_hi_at && now_ms() - s_hi_at < 250.0) {
            int fresh = 0;
            uint32_t *front;
            if (s_hi_new) {             /* take the newest complete frame */
                int t = s_hb_front; s_hb_front = s_hb_mid; s_hb_mid = t;
                s_hi_new = 0;
                fresh = 1;
            }
            front = s_hb[s_hb_front];
            if (s_hi_w != hi_w || s_hi_h != hi_h) {
                if (hi_tex) SDL_DestroyTexture(hi_tex);
                hi_w = s_hi_w; hi_h = s_hi_h;
                hi_tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
                                           SDL_TEXTUREACCESS_STREAMING, (int)hi_w, (int)hi_h);
                SDL_RenderSetLogicalSize(ren, (int)hi_w, (int)hi_h);
                fresh = 1;
            }
            pthread_mutex_unlock(&s_hi_lock);
            if (hi_tex) {
                /* Only the front buffer is ours here, until the next swap. */
                if (fresh) {
                    overlay_draw(front, hi_w, hi_h);
                    xbox_UiDraw(front, hi_w, hi_h);
                    SDL_UpdateTexture(hi_tex, NULL, front, (int)(hi_w * 4));
                    shown_new++;
                }
                SDL_RenderClear(ren);
                SDL_RenderCopy(ren, hi_tex, NULL, NULL);
#if defined(__ANDROID__)
                if (!xbox_UiBlocksInput())
                    touch_pad_render(ren);
#endif
                SDL_RenderPresent(ren);
                snap_trigger_poll(NULL, 0, 0);
                goto shown;
            }
        } else {
            pthread_mutex_unlock(&s_hi_lock);
            if (hi_tex) {
                SDL_DestroyTexture(hi_tex);
                hi_tex = NULL;
                hi_w = hi_h = 0;
                SDL_RenderSetLogicalSize(ren, (int)s_fb_width, (int)s_fb_height);
            }
        }
        idx = __atomic_load_n(&s_present_idx, __ATOMIC_ACQUIRE);
        /* Compose straight into the texture's memory. Copying the frame into
         * s_rgb and then handing the same bytes to SDL_UpdateTexture walked the
         * whole image twice per frame (10 MB each at panel height, measured in
         * docs/android/PERF.md) before every present. s_rgb is still filled
         * when a frame dump was asked for, and when the driver gives a pitch
         * the row copy cannot use. */
        {
            static int dump_armed = -1;
            void *dst = NULL;
            int pitch = 0;
            uint32_t *out = s_rgb;
            int locked = 0;

            if (dump_armed < 0)
                dump_armed = getenv("RECOMP_FB_DUMP") != NULL;
            if (!dump_armed && SDL_LockTexture(tex, NULL, &dst, &pitch) == 0 &&
                pitch == (int)(s_fb_width * 4)) {
                out = (uint32_t *)dst;
                locked = 1;
            }
            if (idx >= 0 && s_present[idx])
                memcpy(out, s_present[idx], (size_t)s_fb_width * s_fb_height * 4);
            else if (s_fb_va && s_fb_pitch) {
                const uint8_t *src = (const uint8_t *)((uintptr_t)s_fb_va + xbox_GetMemoryOffset());
                uint32_t y;
                for (y = 0; y < s_fb_height; y++)
                    fb_convert_row(src + (size_t)y * s_fb_pitch,
                                   out + (size_t)y * s_fb_width,
                                   s_fb_pitch / s_fb_width);
            }
            xbox_FramebufferApplyGamma(out, (size_t)s_fb_width * s_fb_height);
            overlay_draw(out, s_fb_width, s_fb_height);
            xbox_UiDraw(out, s_fb_width, s_fb_height);
            if (locked)
                SDL_UnlockTexture(tex);
            else
                SDL_UpdateTexture(tex, NULL, s_rgb, (int)(s_fb_width * 4));
        }
        shown_new++;
        SDL_RenderClear(ren);
        SDL_RenderCopy(ren, tex, NULL, NULL);
#if defined(__ANDROID__)
        if (!xbox_UiBlocksInput())
            touch_pad_render(ren);
#endif
        SDL_RenderPresent(ren);
        snap_trigger_poll(NULL, 0, 0);
shown:
        {
            double now = now_ms();
            if (now - t0 >= 1000.0) {
                int f = s_flips;
                char tb[128];
                int gap = __atomic_exchange_n(&s_flip_gap_max_us, 0, __ATOMIC_RELAXED);
                snprintf(tb, sizeof tb, "%s | FPS: %.1f | draws: %d", s_title,
                         t0 ? (f - f0) * 1000.0 / (now - t0) : 0.0, s_frame_draws);
                SDL_SetWindowTitle(win, tb);
                snprintf(s_overlay_text, sizeof s_overlay_text, "FPS %d  SHOWN %d  MAX %dMS",
                         f - f0, shown_new, (gap + 500) / 1000);
                shown_new = 0;
                t0 = now; f0 = f;
            }
        }
    }
    if (hi_tex) SDL_DestroyTexture(hi_tex);
    if (tex) SDL_DestroyTexture(tex);
    if (ren) SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    return NULL;
}

#if defined(__APPLE__)
/* macOS: Cocoa windows and events belong to the process's main thread (SDL
 * otherwise blocks dispatching to it). The game runs on another thread
 * (main.c) and the main thread runs the window loop here once asked. */
static pthread_mutex_t s_main_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_main_cond = PTHREAD_COND_INITIALIZER;
static int s_main_want, s_main_quit;

void xbox_FramebufferMainThreadRun(void)
{
    int want;

    pthread_mutex_lock(&s_main_lock);
    while (!s_main_want && !s_main_quit)
        pthread_cond_wait(&s_main_cond, &s_main_lock);
    want = s_main_want;
    pthread_mutex_unlock(&s_main_lock);
    if (want)
        fb_thread(NULL);
}

void xbox_FramebufferMainThreadQuit(void)
{
    pthread_mutex_lock(&s_main_lock);
    s_main_quit = 1;
    pthread_cond_broadcast(&s_main_cond);
    pthread_mutex_unlock(&s_main_lock);
}
#endif

void xbox_FramebufferWindowStart(void)
{
    if (!getenv("RECOMP_FB_WINDOW"))
        return;
    if (__sync_val_compare_and_swap(&s_fb_running, 0, 1) != 0)
        return;
#if defined(__ANDROID__)
    /* SDL video belongs to the thread SDLActivity started (the one running
     * SDL_main), and the game runs on its own thread there: the loop is run
     * by xbox_FramebufferWindowRunHere() instead of a thread of ours. */
    return;
#elif defined(__APPLE__)
    pthread_mutex_lock(&s_main_lock);
    s_main_want = 1;
    pthread_cond_broadcast(&s_main_cond);
    pthread_mutex_unlock(&s_main_lock);
#else
    {
        pthread_t th;
        if (pthread_create(&th, NULL, fb_thread, NULL) == 0)
            pthread_detach(th);
        else
            s_fb_running = 0;
    }
#endif
}

#if defined(__ANDROID__)
/* Run the window/event/blit loop on the calling thread (src/android/sdl_main.c
 * calls this from SDL_main's thread after starting the game). */
void xbox_FramebufferWindowRunHere(void)
{
    s_fb_running = 1;
    fb_thread(NULL);
}
#endif

/* The settings menu overlay: Windows window only for now. */
void xbox_FramebufferMenu(const char *text) { (void)text; }
void xbox_FramebufferSetFpsOverlay(int on) { s_overlay = on != 0; }
int  xbox_FramebufferFpsOverlayOn(void) { return fps_overlay_on(); }
void xbox_FramebufferSetFullscreen(int on) { s_fs_request = on != 0; }
int  xbox_FramebufferIsFullscreen(void) { return s_fullscreen; }

#endif /* !_WIN32 */

/* A message shown for a few seconds under the FPS line (e.g. a setting
 * changed with a key), and in the log. */
void xbox_FramebufferOsd(const char *text)
{
    fprintf(stderr, "  [FBWIN] %s\n", text ? text : "");
#if !defined(_WIN32)
    snprintf(s_osd_text, sizeof s_osd_text, "%s", text ? text : "");
    s_osd_until = now_ms() + 3000.0;
#endif
}

/* The frame's emulated vblank is for the Windows presenter's pacing
 * (fb_present.c); this presenter shows frames as they come. (PR #25) */
void xbox_FramebufferPublishImageVbl(const uint32_t *px, uint32_t w, uint32_t h, double vblank_ms)
{
    (void)vblank_ms;
    xbox_FramebufferPublishImage(px, w, h);
}

/* Frames shared on the GPU are the Windows presenter's (fb_present.c). */
int xbox_FramebufferSharedMake(uint32_t w, uint32_t h, void *handles[20], uint8_t luid[8])
{
    (void)w; (void)h; (void)handles; (void)luid;
    return 0;
}

void xbox_FramebufferPublishShared(int tex, uint32_t w, uint32_t h, double vblank_ms)
{
    (void)tex; (void)w; (void)h; (void)vblank_ms;
}

int xbox_FramebufferSharedClaim(int i)
{
    (void)i;
    return 1;
}

void xbox_FramebufferSharedRelease(int i)
{
    (void)i;
}
