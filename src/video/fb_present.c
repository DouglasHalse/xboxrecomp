/**
 * Show the guest framebuffer in a window.
 *
 * The title renders into its own framebuffer in guest RAM and tells the kernel
 * where it is through AvSetDisplayMode; on hardware the CRTC scans that memory
 * out. Nothing here scans anything out, so however much of the GPU is
 * implemented, none of it is observable. This is the other half: a window that
 * reads that memory and puts it on screen.
 *
 * Deliberately plain GDI rather than the D3D8 layer. The point is to display
 * whatever the guest actually wrote, so the fewer stages between guest memory
 * and the screen the better -- and it must keep working while the D3D8 layer
 * is busy with something else, such as the FMV player's own window.
 * RECOMP_D3D_PRESENT=1 shows the same frames through a D3D11 swap chain of
 * the window's own instead (gpu_present.c): scaled on the GPU, vsync-paced.
 *
 * The window opens at RECOMP_WINDOW_SCALE times the frame (default 2, made
 * smaller until it fits the desktop) and can be resized; the frame is
 * letterboxed to its 4:3 shape. F11 or Alt+Enter toggles borderless
 * fullscreen, RECOMP_FULLSCREEN=1 starts in it. Closing the window ends the
 * process, as the SDL window does.
 *
 * Off unless RECOMP_FB_WINDOW is set.
 */
#include <stdint.h>
#include <stddef.h>
void xbox_FramebufferApplyGamma(uint32_t *px, size_t n);   /* fb_gamma.c */

#if defined(_WIN32)
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* Which keys are down, for the pad stand-in in src/input: this window
 * records them in the shared key table (src/input/keyboard.c).
 *
 * GetAsyncKeyState looked like the cheaper way to ask and does not work
 * here: it reads a state Wine keeps for the X server, and a guest process
 * drawing through GDI never sees it change. The window that has the focus
 * is the thing that receives the keys, so that is what has to remember
 * them. */
#include "keyboard.h"   /* src/input */
#include "gpu_present.h"
#include "kernel/present_cadence.h"
#include "dxgi_vblank.h"
#include "recomp_exit_hook.h"   /* src/platform */
#include <stdbool.h>
#include "pvideo_scanout.h"
#include "../nv2a/nv2a_mmio_hook.h"

extern ptrdiff_t xbox_GetMemoryOffset(void);

static volatile LONG s_fb_running;
static uint32_t      s_fb_va, s_fb_pitch, s_fb_width = 640, s_fb_height = 480;
static uint32_t     *s_rgb;           /* converted 32-bit copy for GDI */

/* A finished frame, taken at the flip and shown until the next one.
 *
 * The window used to convert straight out of guest memory every 16 ms. Even
 * pointed at the buffer the title had just finished, that races the executor
 * drawing the next frame into the other one and, whenever the two swap, puts
 * a half-drawn image on the screen -- which is the flicker. Copying the
 * finished frame once per flip means the window never reads memory the
 * rasteriser is writing, so what it shows cannot be half of anything.
 *
 * The lock also protects the window's copy: two flips can otherwise reuse
 * the buffer the window is still reading. */
static uint32_t     *s_present[2];
static LONG          s_present_idx = -1;   /* -1 until the first flip */
static SRWLOCK       s_present_lock = SRWLOCK_INIT;

/* The last PVIDEO frame shown. A frame stays on screen until the next one or
 * STOP, but once its bank is consumed the title may reuse the memory, so the
 * pixels are kept here rather than read again. */
static uint8_t      *s_pvideo_source;
static size_t        s_pvideo_bytes;
static unsigned      s_pvideo_bank;
static uint32_t      s_pvideo_regs[0x1000 / 4];

/* Draw the video overlay over s_rgb: a newly submitted bank if there is one
 * (copied, drawn, then handed back to the title), else the last frame. */
static void fb_overlay(void)
{
    uint32_t regs[0x1000 / 4];
    unsigned bank;
    bool presented = false;

    if (!s_rgb || !nv2a_hook_pvideo_snapshot(regs)) return;
    if ((regs[NV_PVIDEO_STOP / 4] & 1u) ||
        (s_pvideo_source &&
         regs[(NV_PVIDEO_SIZE_IN + s_pvideo_bank * 4) / 4] == UINT32_MAX)) {
        free(s_pvideo_source);
        s_pvideo_source = NULL;
        if (regs[NV_PVIDEO_STOP / 4] & 1u) return;
    }
    for (bank = 0; bank < 2; ++bank) {
        uint64_t physical = (uint64_t)regs[(NV_PVIDEO_BASE + bank * 4) / 4] +
                            regs[(NV_PVIDEO_OFFSET + bank * 4) / 4];
        unsigned pitch = regs[(NV_PVIDEO_FORMAT + bank * 4) / 4] & NV_PVIDEO_FORMAT_PITCH;
        unsigned height = (regs[(NV_PVIDEO_SIZE_IN + bank * 4) / 4] >> 16) & 0x7ff;
        uint64_t bytes = (uint64_t)pitch * height;
        uintptr_t va;
        MEMORY_BASIC_INFORMATION mapping;
        uint8_t *snapshot;

        if (!(regs[NV_PVIDEO_BUFFER / 4] & (1u << (bank * 4u)))) continue;
        if (!bytes || physical + bytes > 0x04000000u) continue;
        va = (uintptr_t)(0x80000000u + (uint32_t)physical) +
             (uintptr_t)xbox_GetMemoryOffset();
        if (!VirtualQuery((const void *)va, &mapping, sizeof(mapping)) ||
            mapping.State != MEM_COMMIT ||
            (mapping.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
            bytes > mapping.RegionSize - (size_t)(va - (uintptr_t)mapping.BaseAddress))
            continue;
        snapshot = (uint8_t *)malloc((size_t)bytes);
        if (!snapshot) continue;
        memcpy(snapshot, (const void *)va, (size_t)bytes);
        if (!pvideo_scanout(regs, snapshot, (size_t)bytes, s_rgb,
                            s_fb_width, s_fb_height, bank)) {
            free(snapshot);
            continue;
        }
        free(s_pvideo_source);
        s_pvideo_source = snapshot;
        s_pvideo_bytes = (size_t)bytes;
        s_pvideo_bank = bank;
        memcpy(s_pvideo_regs, regs, sizeof(s_pvideo_regs));
        presented = true;
        nv2a_hook_pvideo_consume(bank);
    }
    if (!presented && s_pvideo_source)
        pvideo_scanout(s_pvideo_regs, s_pvideo_source, s_pvideo_bytes, s_rgb,
                       s_fb_width, s_fb_height, s_pvideo_bank);
}

/* The window's client area in pixels, kept by the window thread (0 until
 * the window exists, or while minimised): a renderer can match its frame's
 * shape to it. */
static volatile LONG s_client_w, s_client_h;

int xbox_FramebufferClientSize(int *w, int *h)
{
    LONG cw = s_client_w, ch = s_client_h;
    if (cw <= 0 || ch <= 0)
        return 0;
    *w = (int)cw; *h = (int)ch;
    return 1;
}

void xbox_FramebufferWindowSet(uint32_t fb_va, uint32_t pitch)
{
    /* RECOMP_FB_VA pins the window to one guest address instead of following
     * whichever surface is being drawn into. A black window cannot distinguish
     * "the read path is broken" from "the title rendered black", and pointing
     * it at memory known to have content settles that. */
    const char *pin = getenv("RECOMP_FB_VA");

    s_fb_va = pin ? (uint32_t)strtoul(pin, NULL, 0) : fb_va;
    if (pitch)
        s_fb_pitch = pitch;
}

/* Vertical anti-aliasing factor of the surface being shown: 2 for 2x2, where
 * the surface has twice the rows as well as twice the columns, and 1 for
 * everything else (2x1 included). Only the pushbuffer executor knows it. */
static uint32_t s_fb_aa_sy = 1;

void xbox_FramebufferWindowSetAA(uint32_t sy)
{
    s_fb_aa_sy = sy ? sy : 1;
}

/* Called by the pushbuffer executor when the title flips. */
void xbox_FramebufferWindowPresent(uint32_t fb_va, uint32_t pitch)
{
    const uint8_t *src;
    LONG next;
    uint32_t bpp, x, y;

    if (!s_fb_running || !fb_va || !pitch)
        return;
    if (getenv("RECOMP_FB_VA"))
        return;                       /* pinned: leave the old path alone */
    AcquireSRWLockExclusive(&s_present_lock);
    next = (s_present_idx == 0) ? 1 : 0;
    if (!s_present[next]) {
        s_present[next] = (uint32_t *)calloc((size_t)s_fb_width * s_fb_height,
                                             4);
        if (!s_present[next]) {
            ReleaseSRWLockExclusive(&s_present_lock);
            fprintf(stderr, "  [FBWIN] cannot allocate a presentation frame\n");
            return;
        }
    }
    bpp = pitch / s_fb_width;
    src = (const uint8_t *)((uintptr_t)fb_va + xbox_GetMemoryOffset());
    for (y = 0; y < s_fb_height; y++) {
        const uint8_t *row = src + (size_t)y * pitch * (bpp == 8 ? s_fb_aa_sy : 1);
        uint32_t *dst = s_present[next] + (size_t)y * s_fb_width;

        if (bpp == 4) {
            memcpy(dst, row, (size_t)s_fb_width * 4);
        } else if (bpp == 8) {
            /* 2x-wide anti-aliased 32-bit surface: every other pixel, as in
             * fb_convert. */
            const uint32_t *p = (const uint32_t *)row;
            for (x = 0; x < s_fb_width; x++)
                dst[x] = p[x * 2];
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
    s_present_idx = next;
    ReleaseSRWLockExclusive(&s_present_lock);
}

static int fb_copy_presented_frame(uint32_t *dst)
{
    int copied = 0;

    AcquireSRWLockShared(&s_present_lock);
    if (s_present_idx >= 0) {
        memcpy(dst, s_present[s_present_idx],
               (size_t)s_fb_width * s_fb_height * 4);
        copied = 1;
    }
    ReleaseSRWLockShared(&s_present_lock);
    return copied;
}
/* A finished frame straight from a GPU backend, at its own (possibly higher)
 * resolution: shown instead of the guest surface while they keep coming
 * (the guest copy still feeds screenshots and the GDI fallback). Same
 * two-buffer publication as above. */
/* Three buffers, so neither side ever waits or copies for the other: the
 * flip thread writes into its back buffer and swaps it with the middle
 * ("latest", flag 4 = not shown yet); the window thread swaps its front
 * buffer with the middle when it holds a new frame, then uploads straight
 * from the front buffer. (It was two buffers and a 29 MB copy per window
 * pass at 5120x1440, plus a CPU gamma pass -- 8 ms of work, ~90 passes a
 * second, presenting each frame up to a pass late: uneven, choppy motion
 * at a steady 60 FPS.) */
static uint32_t     *s_hi[3];
static uint32_t      s_hi_w[3], s_hi_h[3];
static size_t        s_hi_cap[3];
static LONG          s_hi_back = 0;        /* flip thread's */
static LONG          s_hi_front = 2;       /* window thread's */
static int           s_hi_have;            /* the front buffer holds a frame */
static volatile LONG s_hi_mid = 1;         /* index | 4 when new */
static volatile LONG s_hi_tick;           /* tick of the last one */
static volatile LONG s_hi_serial;         /* +1 per published frame */
static HANDLE        s_hi_event;          /* set per published frame */

/* Each frame's emulated vblank, for the presenter's pacing (host ms on the
 * QPC clock). The title's port pushes, on its own thread, the vblank of the
 * tick each rendered frame belongs to (xbox_FrameVblankPush, once per
 * present); the backend pops one per flip (xbox_FrameVblankPop) and
 * publishes the frame with it. Taken at publish time instead, a frame whose
 * render took about one period got the vblank before or after its own from
 * frame to frame -- a period of judder in where it was aimed. One producer,
 * one consumer: a full FIFO drops the new entry, an empty one gives 0. */
static double s_hi_vbl[3];                 /* each buffer's frame's vblank, ms */
static uint64_t s_hi_arr[3];               /* when each buffer's frame was published, ns */
static double s_pub_vbl;                   /* set by xbox_FramebufferPublishImageVbl */

void xbox_FramebufferPublishImageVbl(const uint32_t *px, uint32_t w, uint32_t h, double vblank_ms)
{
    extern void xbox_FramebufferPublishImage(const uint32_t *px, uint32_t w, uint32_t h);
    s_pub_vbl = vblank_ms;
    xbox_FramebufferPublishImage(px, w, h);
    s_pub_vbl = 0.0;
}

void xbox_FramebufferPublishImage(const uint32_t *px, uint32_t w, uint32_t h)
{
    LONG b = s_hi_back;
    size_t n = (size_t)w * h;
    if (!s_fb_running || !px || !n)
        return;
    if (s_hi_cap[b] < n) {
        free(s_hi[b]);
        s_hi[b] = (uint32_t *)malloc(n * 4);
        s_hi_cap[b] = s_hi[b] ? n : 0;
        if (!s_hi[b])
            return;
    }
    memcpy(s_hi[b], px, n * 4);
    s_hi_w[b] = w; s_hi_h[b] = h;
    s_hi_vbl[b] = s_pub_vbl;
    s_hi_arr[b] = gpu_present_now_ns();
    s_hi_back = InterlockedExchange(&s_hi_mid, b | 4) & 3;
    InterlockedExchange(&s_hi_tick, (LONG)GetTickCount());
    InterlockedIncrement(&s_hi_serial);
    if (s_hi_event)
        SetEvent(s_hi_event);
}

/* Window thread: take the newest frame if there is one (1), else keep the
 * front buffer (0). */
static int hi_acquire(void)
{
    if (!(s_hi_mid & 4))
        return 0;
    s_hi_front = InterlockedExchange(&s_hi_mid, s_hi_front) & 3;
    s_hi_have = 1;
    return 1;
}


/* Title bar, the way ps3recomp's window shows it. Written by the flip,
 * read once a second by the window thread; a torn read shows one stale
 * number for a second, which nobody can tell apart from a real one. */
static wchar_t       s_title[48] = L"Xbox Recomp";
static volatile LONG s_flips;
/* Cumulative window-loop counts for the title (xbox_FramebufferCounters):
 * frames presented that were new, and loop passes (presents). */
static volatile LONG s_tot_shown, s_tot_loops;

void xbox_FramebufferCounters(long *flips, long *shown, long *loops)
{
    if (flips) *flips = s_flips;
    if (shown) *shown = s_tot_shown;
    if (loops) *loops = s_tot_loops;
}
static volatile LONG s_frame_draws;

void xbox_FramebufferWindowSetTitle(const uint16_t *name, int max_chars)
{
    int i;
    for (i = 0; i < max_chars && i < 47 && name[i]; i++)
        s_title[i] = (wchar_t)name[i];
    if (i)
        s_title[i] = 0;
}

/* RECOMP_FRAME_STATS=1: frame times from the flips themselves, once a second:
 *   [FRAMES] n 11 fps 10.9 p50 88.1 p99 120.4 max 131.0 ms draws 612
 * The title-bar FPS is a 1 s average; a 60 FPS target is about the slow
 * frames, so this reports the distribution (tools/bench.ps1 parses it). */
static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static void frame_stats_note(uint32_t draws)
{
    static int on = -1;
    static LARGE_INTEGER freq, last, window;
    static double dt[2048];
    static int n;
    LARGE_INTEGER now;

    if (on < 0) {
        const char *e = getenv("RECOMP_FRAME_STATS");
        on = e && *e && *e != '0';
        QueryPerformanceFrequency(&freq);
    }
    if (!on)
        return;
    QueryPerformanceCounter(&now);
    {
        /* A slow frame (> 22 ms between flips): how much of it the GPU
         * executor spent executing -- busy close to the whole interval means
         * the frame's GPU work did not fit, little means the title was late
         * handing it over. Up to 10 a second. */
        extern double xbox_Nv2aExecBusyMs(void);
        static double busy_last;
        static int slow_said;
        double busy = xbox_Nv2aExecBusyMs();
        if (last.QuadPart) {
            double d = (double)(now.QuadPart - last.QuadPart) * 1000.0 / (double)freq.QuadPart;
            if (d > 22.0 && slow_said < 10) {
                slow_said++;
                fprintf(stderr, "[SLOWFRAME] %.1f ms, executor busy %.1f ms, draws %u\n",
                        d, busy - busy_last, draws);
            }
        }
        busy_last = busy;
        if (!n)
            slow_said = 0;
    }
    if (last.QuadPart && n < (int)(sizeof dt / sizeof dt[0]))
        dt[n++] = (double)(now.QuadPart - last.QuadPart) * 1000.0 / (double)freq.QuadPart;
    last = now;
    if (!window.QuadPart)
        window = now;
    if ((double)(now.QuadPart - window.QuadPart) / (double)freq.QuadPart >= 1.0 && n) {
        double secs = (double)(now.QuadPart - window.QuadPart) / (double)freq.QuadPart;
        qsort(dt, (size_t)n, sizeof dt[0], cmp_double);
        fprintf(stderr, "[FRAMES] n %d fps %.1f p50 %.1f p99 %.1f max %.1f ms draws %u\n",
                n, n / secs, dt[n / 2], dt[(n * 99) / 100 < n ? (n * 99) / 100 : n - 1],
                dt[n - 1], draws);
        fflush(stderr);
        n = 0;
        window = now;
    }
}

/* For the FPS overlay: the longest gap between flips, this second. */
static volatile LONG s_flip_gap_max_us;

void xbox_FramebufferWindowFrameStats(uint32_t draws)
{
    {
        static LARGE_INTEGER freq, last;
        LARGE_INTEGER now;
        if (!freq.QuadPart)
            QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&now);
        if (last.QuadPart) {
            LONG us = (LONG)((now.QuadPart - last.QuadPart) * 1000000 / freq.QuadPart);
            if (us > s_flip_gap_max_us)
                InterlockedExchange(&s_flip_gap_max_us, us);
        }
        last = now;
    }
    InterlockedIncrement(&s_flips);
    InterlockedExchange(&s_frame_draws, (LONG)draws);
    frame_stats_note(draws);
}

/* Alt+Enter / F11: borderless fullscreen on the window's monitor, and back.
 * (DXGI's own Alt+Enter, exclusive mode at the frame's 640x480, is off --
 * gpu_present.c; the presenter letterboxes to any size.) */
static volatile int s_fullscreen;       /* xbox_FramebufferIsFullscreen */
static HWND s_fb_hwnd;                  /* for requests from other threads */
#define WM_FB_REQUEST (WM_APP + 0x51)   /* wParam 1: fullscreen on/off (lParam) */

static void fb_toggle_fullscreen(HWND h)
{
    static int full;
    static RECT saved;
    static LONG_PTR saved_style;
    if (!full) {
        MONITORINFO mi;
        mi.cbSize = sizeof mi;
        if (!GetMonitorInfoA(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi))
            return;
        GetWindowRect(h, &saved);
        saved_style = GetWindowLongPtrA(h, GWL_STYLE);
        SetWindowLongPtrA(h, GWL_STYLE, (saved_style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
        SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        full = 1;
    } else {
        SetWindowLongPtrA(h, GWL_STYLE, saved_style);
        SetWindowPos(h, NULL, saved.left, saved.top, saved.right - saved.left,
                     saved.bottom - saved.top, SWP_FRAMECHANGED | SWP_NOZORDER | SWP_SHOWWINDOW);
        full = 0;
    }
    s_fullscreen = full;
    fprintf(stderr, "[FBWIN] fullscreen %s\n", full ? "on" : "off");
}

/* From any thread: the window thread switches (WM_FB_REQUEST). */
void xbox_FramebufferSetFullscreen(int on)
{
    if (s_fb_hwnd && (on != 0) != (s_fullscreen != 0))
        PostMessageA(s_fb_hwnd, WM_FB_REQUEST, 1, on);
}

int xbox_FramebufferIsFullscreen(void)
{
    return s_fullscreen;
}

/* FPS overlay (F3, or RECOMP_FPS_OVERLAY=1 to start with it on): drawn
 * into the presented image's top-left corner, once a second refreshed:
 *   FPS 60  SHOWN 60  MAX 18MS
 * FPS = frames the game flipped, SHOWN = new frames that reached the window
 * (fewer: the window loop missed some), MAX = the longest gap between two
 * flips. A 5x7 pixel font, scaled with the image. */
static volatile LONG s_overlay = -1;
static LONG s_pres_shown, s_pres_loops;  /* window thread only */
static double s_pres_work, s_pres_work_max, s_pres_present;

static double pres_now_ms(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart)
        QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}
static char s_overlay_text[48];

static void fps_overlay_toggle(void)
{
    if (s_overlay < 0) {
        const char *e = getenv("RECOMP_FPS_OVERLAY");
        s_overlay = e && *e && *e != '0';
    }
    InterlockedExchange(&s_overlay, !s_overlay);
}

void xbox_FramebufferSetFpsOverlay(int on)
{
    InterlockedExchange(&s_overlay, on != 0);
}

int xbox_FramebufferFpsOverlayOn(void);

static int fps_overlay_on(void)
{
    if (s_overlay < 0) {
        const char *e = getenv("RECOMP_FPS_OVERLAY");
        s_overlay = e && *e && *e != '0';
    }
    return s_overlay > 0;
}

int xbox_FramebufferFpsOverlayOn(void)
{
    return fps_overlay_on();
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
        {'%', {0x18,0x19,0x02,0x04,0x08,0x13,0x03}}, {'>', {0x08,0x04,0x02,0x01,0x02,0x04,0x08}},
        {'<', {0x02,0x04,0x08,0x10,0x08,0x04,0x02}}, {'+', {0x00,0x04,0x04,0x1F,0x04,0x04,0x00}},
        {',', {0x00,0x00,0x00,0x00,0x0C,0x04,0x08}}, {'=', {0x00,0x00,0x1F,0x00,0x1F,0x00,0x00}},
        {'\'', {0x04,0x04,0x08,0x00,0x00,0x00,0x00}}, {'!', {0x04,0x04,0x04,0x04,0x04,0x00,0x04}},
        {'?', {0x0E,0x11,0x01,0x02,0x04,0x00,0x04}}, {'&', {0x0C,0x12,0x14,0x08,0x15,0x12,0x0D}}};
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
    for (y = y0; y < y0 + bh && y < (int)h; y++)      /* darkened box */
        for (x = x0; x < x0 + bw; x++) {
            uint32_t p = px[(size_t)y * w + x];
            px[(size_t)y * w + x] = (p >> 2) & 0x3F3F3F;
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
                            px[(size_t)y * w + x] = 0xFFFFFF;
    }
}

/* xbox_FramebufferOsd: a message shown for a few seconds under the FPS
 * line (e.g. a setting changed with a key). */
static char s_osd_text[64];
static volatile LONG s_osd_until;

void xbox_FramebufferOsd(const char *text)
{
    snprintf(s_osd_text, sizeof s_osd_text, "%s", text ? text : "");
    InterlockedExchange(&s_osd_until, (LONG)GetTickCount() + 3000);
}

/* xbox_FramebufferMenu: a menu over the frame (a title's settings menu).
 * Lines separated by '\n'; the first is the title; a line starting with
 * '>' is the selected one (drawn highlighted, without the '>'). NULL or ""
 * takes it away. */
static char s_menu_text[2048];
static volatile LONG s_menu_on;
static SRWLOCK s_menu_lock = SRWLOCK_INIT;

void xbox_FramebufferMenu(const char *text)
{
    AcquireSRWLockExclusive(&s_menu_lock);
    snprintf(s_menu_text, sizeof s_menu_text, "%s", text ? text : "");
    ReleaseSRWLockExclusive(&s_menu_lock);
    InterlockedExchange(&s_menu_on, text && *text);
}

static void menu_text_at(uint32_t *px, uint32_t w, uint32_t h, const char *t, int len,
                         int x0, int y0, int sc, uint32_t color)
{
    int i, r, cx, x, y;
    for (i = 0; i < len; i++) {
        const unsigned char *g = glyph(t[i]);
        int gx = x0 + i * 6 * sc;
        if (!g)
            continue;
        for (r = 0; r < 7; r++)
            for (cx = 0; cx < 5; cx++)
                if (g[r] & (0x10 >> cx))
                    for (y = y0 + r * sc; y < y0 + (r + 1) * sc && y < (int)h; y++)
                        for (x = gx + cx * sc; x < gx + (cx + 1) * sc && x < (int)w; x++)
                            if (x >= 0 && y >= 0)
                                px[(size_t)y * w + x] = color;
    }
}

/* The menu laid out for a frame fw x fh and painted into px (pw x ph),
 * shifted by (-offx, -offy): the frame itself (offsets 0, the panel
 * darkens what is under it), or a box of the panel's own size for the
 * shared-texture path (solid panel, shown as an overlay). *rect, when
 * given, gets the panel's place in the frame. 0 when there is no menu. */
static int menu_paint(uint32_t *px, uint32_t pw, uint32_t ph, int offx, int offy,
                      uint32_t fw, uint32_t fh, int solid, int rect[4])
{
    char text[2048];
    const char *lines[64];
    int lens[64], n = 0, maxlen = 0, sc, lh, bw, bh, bx, by, i, x, y;
    char *p;
    if (!s_menu_on || fw < 160 || fh < 120)
        return 0;
    AcquireSRWLockShared(&s_menu_lock);
    memcpy(text, s_menu_text, sizeof text);
    ReleaseSRWLockShared(&s_menu_lock);
    text[sizeof text - 1] = 0;
    for (p = text; *p && n < 64; ) {
        char *e = strchr(p, '\n');
        if (e) *e = 0;
        lines[n] = p;
        lens[n] = (int)strlen(p);
        if (lens[n] > maxlen) maxlen = lens[n];
        n++;
        if (!e) break;
        p = e + 1;
    }
    if (!n)
        return 0;
    sc = (int)(fh / 300u);
    if (sc < 2) sc = 2;
    while (sc > 1 && ((maxlen + 4) * 6 * sc > (int)fw || (n + 2) * 11 * sc > (int)fh))
        sc--;
    lh = 11 * sc;
    bw = (maxlen + 4) * 6 * sc;
    bh = (n + 1) * lh + lh / 2;
    bx = ((int)fw - bw) / 2; by = ((int)fh - bh) / 2;
    if (bx < 0) bx = 0;
    if (by < 0) by = 0;
    if (rect) { rect[0] = bx; rect[1] = by; rect[2] = bw; rect[3] = bh; }
    if (!px)
        return 1;
    bx -= offx; by -= offy;
    for (y = by < 0 ? 0 : by; y < by + bh && y < (int)ph; y++)          /* the panel */
        for (x = bx < 0 ? 0 : bx; x < bx + bw && x < (int)pw; x++) {
            uint32_t q = px[(size_t)y * pw + x];
            px[(size_t)y * pw + x] = solid ? 0x0E121Au : ((q >> 4) & 0x0F0F0F) + 0x0E121A;
        }
    for (i = 0; i < n; i++) {
        int sel = lines[i][0] == '>';
        const char *t = lines[i] + sel;
        int len = lens[i] - sel, ty = by + lh / 2 + i * lh + (i ? lh / 2 : 0);
        uint32_t col = i == 0 ? 0x80D0FF : 0xE8E8E8;
        if (sel) {
            for (y = ty - sc * 2; y < ty + 9 * sc && y < (int)ph; y++)
                for (x = bx + sc * 3; x < bx + bw - sc * 3 && x < (int)pw; x++)
                    if (x >= 0 && y >= 0)
                        px[(size_t)y * pw + x] = 0x24507A;
            col = 0xFFE060;
        }
        menu_text_at(px, pw, ph, t, len, bx + 2 * 6 * sc, ty, sc, col);
    }
    return 1;
}

static void menu_draw(uint32_t *px, uint32_t w, uint32_t h)
{
    if (px)
        menu_paint(px, w, h, 0, 0, w, h, 0, NULL);
}

static void fps_overlay_draw(uint32_t *px, uint32_t w, uint32_t h)
{
    char text[64];
    int sc = (int)(h / 240u), y0;
    if (!px || w < 64 || h < 32)
        return;
    if (sc < 2) sc = 2;
    y0 = sc * 3;
    if (fps_overlay_on()) {
        memcpy(text, s_overlay_text, sizeof s_overlay_text);
        text[sizeof s_overlay_text - 1] = 0;
        overlay_line(px, w, h, text, sc * 3, y0, sc);
        y0 += 11 * sc;
    }
    if ((LONG)GetTickCount() - s_osd_until < 0) {
        memcpy(text, s_osd_text, sizeof text);
        text[sizeof text - 1] = 0;
        overlay_line(px, w, h, text, sc * 3, y0, sc);
    }
}

/* Once a second from the window thread: the overlay's numbers, and with
 * RECOMP_FRAME_STATS the window loop's own (loops, new frames, time spent
 * copying + gamma + upload before Present, and in Present). */
typedef struct { uint32_t count; pc_aim aim; } PcAimRec;
static pc_pacer  s_pacer;
static int       s_pstrat = -1, s_pvrr = -2, s_odd_warned;
static uint64_t  s_odd_since;                   /* timed-odd on a fixed display since */
static double    s_phz;
static uint64_t  s_pprobe;
static PcAimRec  s_paims[8];
static uint32_t  s_paim_n, s_glass_count;
static uint64_t  s_glass_prev;
static int       s_g_shown, s_g_long;
static double    s_g_max, s_g_min = 1e9;
static uint32_t  s_g_slips0, s_g_lates0;
static uint64_t  s_p_prev;                      /* the last present call */
static double    s_p_min = 1e9, s_p_max;
static double    s_lag_min = 1e9, s_lag_max;    /* vblank -> picked up, ms */
static int       s_p_late;                      /* picked up after its aim */
static float     s_lags[128];                   /* this second's vblank -> frame, ms */
static int       s_nlags;

static void pacing_second(void);
static int  pacing_uneven_now(uint64_t now);
static void present_second(LONG flips_delta, LONG shown, LONG loops, double work_ms,
                           double work_max, double present_ms)
{
    LONG gap = InterlockedExchange(&s_flip_gap_max_us, 0);
    snprintf(s_overlay_text, sizeof s_overlay_text, "FPS %ld  SHOWN %ld  MAX %ldMS%s",
             (long)flips_delta, (long)shown, (long)((gap + 500) / 1000),
             pacing_uneven_now(gpu_present_now_ns()) ? "  UNEVEN AT THIS HZ" : "");
    pacing_second();
    if (getenv("RECOMP_FRAME_STATS")) {
        fprintf(stderr, "[PRESENT] loops %ld new %ld | work avg %.1f max %.1f ms, present avg %.1f ms\n",
                (long)loops, (long)shown, loops ? work_ms / loops : 0.0, work_max,
                loops ? present_ms / loops : 0.0);
    }
}

static LRESULT CALLBACK fb_wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if ((m == WM_SYSKEYDOWN && w == VK_RETURN && (l & (1 << 29)) && !(l & (1 << 30)))
        || (m == WM_KEYDOWN && w == VK_F11 && !(l & (1 << 30)))) {
        fb_toggle_fullscreen(h);
        return 0;                       /* not an Enter for the game */
    }
    if (m == WM_KEYDOWN && w == VK_F3 && !(l & (1 << 30))) {
        fps_overlay_toggle();
        return 0;
    }
    if (m == WM_SYSKEYDOWN && w == VK_RETURN)
        return 0;                       /* auto-repeat of Alt+Enter */
    if (m == WM_FB_REQUEST) {
        if (w == 1 && (l != 0) != (s_fullscreen != 0))
            fb_toggle_fullscreen(h);
        return 0;
    }
    switch (m) {
    case WM_CLOSE:
    case WM_DESTROY:
        /* Closing the window quits the game. Only stopping this thread left
         * every other thread running -- the audio played on and the process
         * had to be ended in Task Manager. The game has no clean exit path
         * of its own (the console never quits), so end the process here;
         * RECOMP_CLOSE_KEEPS_RUNNING=1 keeps the old behaviour. */
        InterlockedExchange(&s_fb_running, 0);
        if (!getenv("RECOMP_CLOSE_KEEPS_RUNNING")) {
            extern void xbox_BeforeExit(void);
            fprintf(stderr, "  [FBWIN] window closed: exiting\n");
            recomp_exit_hook_run("window");
            fflush(stderr);
            fflush(stdout);
            xbox_BeforeExit();
            TerminateProcess(GetCurrentProcess(), 0);
        }
        return 0;

    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        xbox_InputKeySet((int)w, 1);
        /* A Shift, Ctrl or Alt is also its side's key, for bindings to
         * "lshift" and the like; wParam stays the either-side one. */
        {
            int side = xbox_InputWin32SideVk((int)w, (uint32_t)l);
            if (side)
                xbox_InputKeySet(side, 1);
        }
        /* RECOMP_KEY_TRACE: each key as it arrives, edge-triggered.
         *
         * The obvious diagnostic -- sampling which keys are held, once a
         * second, from the input path -- cannot tell a key that was never
         * pressed from one that was tapped: a 100 ms press is caught about
         * one time in ten. That ambiguity is expensive when the only way
         * to test is to ask someone to press a key and describe what
         * happened. This answers "did it arrive" on its own. */
        if (getenv("RECOMP_KEY_TRACE")) {
            static unsigned n;
            if (n++ < 40) {
                fprintf(stderr, "  [KEY] down vk=0x%02X\n", (unsigned)w);
                fflush(stderr);
            }
        }
        /* System keys still go to Windows, or Alt+F4 stops closing us. */
        return m == WM_SYSKEYDOWN ? DefWindowProcA(h, m, w, l) : 0;

    case WM_KEYUP:
    case WM_SYSKEYUP:
        xbox_InputKeySet((int)w, 0);
        {
            int side = xbox_InputWin32SideVk((int)w, (uint32_t)l);
            if (side)
                xbox_InputKeySet(side, 0);
            /* With both Shifts down Windows sends one key-up, for the
             * last released, so the other side would stay held. Autorepeat
             * sets a Shift still down again. */
            if (w == VK_SHIFT) {
                xbox_InputKeySet(VK_LSHIFT, 0);
                xbox_InputKeySet(VK_RSHIFT, 0);
            }
        }
        return m == WM_SYSKEYUP ? DefWindowProcA(h, m, w, l) : 0;

    /* Mouse buttons go in the same table, for bindings that name them.
     * Capturing the mouse while one is down delivers its release even
     * outside the window. */
    case WM_LBUTTONDOWN: case WM_LBUTTONUP:
    case WM_RBUTTONDOWN: case WM_RBUTTONUP:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP:
    case WM_XBUTTONDOWN: case WM_XBUTTONUP:
        {
            int down = 0;
            int vk = xbox_InputWin32MouseVk(m, (uint32_t)w, &down);
            if (vk)
                xbox_InputKeySet(vk, down);
            if (down)
                SetCapture(h);
            else if (!(w & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON | MK_XBUTTON1 | MK_XBUTTON2)))
                ReleaseCapture();
        }
        return m == WM_XBUTTONDOWN || m == WM_XBUTTONUP ? TRUE : 0;

    /* Alt-tabbing away with a key held would leave it held for ever. */
    case WM_KILLFOCUS:
        xbox_InputKeysClear();
        fprintf(stderr, "[FBWIN] focus lost\n");
        return 0;

    case WM_SETFOCUS:
        fprintf(stderr, "[FBWIN] focus gained\n");
        break;
    }
    return DefWindowProcA(h, m, w, l);
}

/* The display formats an Xbox front buffer is actually set to. The pitch says
 * how wide a row is in bytes, so pitch/width gives the pixel size; the exact
 * component layout only matters for 16-bit, where 5:6:5 and 1:5:5:5 differ. */
static void fb_convert(const uint8_t *src, uint32_t bpp)
{
    uint32_t x, y;

    for (y = 0; y < s_fb_height; y++) {
        const uint8_t *row = src + (size_t)y * s_fb_pitch
                           * (bpp == 8 ? s_fb_aa_sy : 1);
        uint32_t *dst = s_rgb + (size_t)y * s_fb_width;

        if (bpp == 4) {
            memcpy(dst, row, (size_t)s_fb_width * 4);
        } else if (bpp == 8) {
            /* A 2x-wide anti-aliased 32-bit surface (pitch = 2 * width * 4):
             * take every other pixel. X-Men Legends renders its 640-wide
             * frame into a 1280-wide surface, which read as "8 bytes per
             * pixel" and showed black. */
            const uint32_t *p = (const uint32_t *)row;
            for (x = 0; x < s_fb_width; x++)
                dst[x] = p[x * 2];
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
}

/* Write what the window is currently showing to a 24-bit BMP.
 *
 * A black window is ambiguous: it means either that the read path is wrong or
 * that the title really did render black. Dumping the same converted pixels
 * the window draws settles which, and does it without a screenshot. */
static int s_dump_quiet;

int xbox_FramebufferDumpBmp(const char *path)
{
    FILE *f;
    const uint32_t *pix = s_rgb;
    uint32_t *hi = NULL;
    uint32_t w = s_fb_width, h = s_fb_height;
    uint32_t row, img, total, y, x;
    uint8_t hdr[54], *line;

    if (!s_rgb || !s_fb_va)
        return -1;
    {
        /* A backend publishing its own full-resolution frames: dump that,
         * gamma applied as on screen. */
        /* (called on the window thread, which owns the front buffer) */
        LONG k = s_hi_front;
        if (s_hi_have && (LONG)GetTickCount() - s_hi_tick < 500) {
            size_t n = (size_t)s_hi_w[k] * s_hi_h[k];
            hi = (uint32_t *)malloc(n * 4);
            if (hi) {
                memcpy(hi, s_hi[k], n * 4);
                xbox_FramebufferApplyGamma(hi, n);
                pix = hi; w = s_hi_w[k]; h = s_hi_h[k];
            }
        }
    }
    row = ((w * 3u) + 3u) & ~3u;
    img = row * h; total = 54u + img;
    f = fopen(path, "wb");
    if (!f) {
        free(hi);
        return -1;
    }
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
        const uint32_t *src = pix + (size_t)(h - 1 - y) * w;
        for (x = 0; x < w; x++) {
            line[x * 3 + 0] = (uint8_t)(src[x] & 0xFF);
            line[x * 3 + 1] = (uint8_t)((src[x] >> 8) & 0xFF);
            line[x * 3 + 2] = (uint8_t)((src[x] >> 16) & 0xFF);
        }
        fwrite(line, 1, row, f);
    }
    free(line);
    free(hi);
    fclose(f);
    if (!s_dump_quiet)
        fprintf(stderr, "  [FBWIN] wrote %s (%ux%u from 0x%08X)\n",
                path, w, h, s_fb_va);
    return 0;
}

/* RECOMP_SNAP_TRIGGER=<file>: when the file appears, write the frame being
 * shown to the BMP path it contains and delete it. Screenshots taken from
 * inside work whatever presents the frame -- PrintWindow cannot read a D3D11
 * swap chain -- and with the window covered (tools\live.ps1 snap uses it). */
/* RECOMP_SNAP_SEQ=N with the snapshot trigger: the next N frames the window
 * presents, one after another (copied to memory as they come, written as
 * <path>_NN.bmp once all are in) -- frame-to-frame changes such as a HUD
 * element jumping, which single screenshots seconds apart cannot show. */
static int       s_seq_want, s_seq_have;
static uint32_t *s_seq_px[64];
static uint32_t  s_seq_w[64], s_seq_h[64];
static char      s_seq_base[MAX_PATH];

static void seq_write_bmp(const char *path, const uint32_t *px, uint32_t w, uint32_t h)
{
    FILE *f = fopen(path, "wb");
    uint32_t row = (w * 3u + 3u) & ~3u, img = row * h, total = 54u + img, y, x;
    uint8_t hdr[54] = {'B', 'M'}, *line;
    if (!f)
        return;
    memcpy(hdr + 2, &total, 4); hdr[10] = 54; hdr[14] = 40;
    memcpy(hdr + 18, &w, 4); memcpy(hdr + 22, &h, 4); hdr[26] = 1; hdr[28] = 24;
    memcpy(hdr + 34, &img, 4);
    fwrite(hdr, 1, 54, f);
    line = (uint8_t *)calloc(1, row);
    for (y = h; line && y-- > 0;) {
        const uint32_t *src = px + (size_t)y * w;
        for (x = 0; x < w; x++) {
            line[x * 3] = (uint8_t)src[x]; line[x * 3 + 1] = (uint8_t)(src[x] >> 8);
            line[x * 3 + 2] = (uint8_t)(src[x] >> 16);
        }
        fwrite(line, 1, row, f);
    }
    free(line);
    fclose(f);
}

static void seq_frame(const uint32_t *px, uint32_t w, uint32_t h)
{
    int i;
    if (s_seq_have >= s_seq_want)
        return;
    i = s_seq_have;
    s_seq_px[i] = (uint32_t *)malloc((size_t)w * h * 4);
    if (s_seq_px[i]) {
        memcpy(s_seq_px[i], px, (size_t)w * h * 4);
        s_seq_w[i] = w; s_seq_h[i] = h;
    }
    if (++s_seq_have == s_seq_want) {
        char p[MAX_PATH + 16];
        for (i = 0; i < s_seq_want; i++) {
            if (s_seq_px[i]) {
                snprintf(p, sizeof p, "%s_%02d.bmp", s_seq_base, i);
                seq_write_bmp(p, s_seq_px[i], s_seq_w[i], s_seq_h[i]);
                free(s_seq_px[i]);
                s_seq_px[i] = NULL;
            }
        }
        fprintf(stderr, "[FBWIN] %d consecutive frames written to %s_NN.bmp\n", s_seq_want, s_seq_base);
        s_seq_want = s_seq_have = 0;
    }
}

static volatile LONG s_sh_tick;   /* when a shared frame was last published (below) */

static void snap_trigger_poll(void)
{
    static int checked;
    static const char *trig;
    FILE *f;
    char path[MAX_PATH];
    size_t n;

    if (!checked) {
        checked = 1;
        trig = getenv("RECOMP_SNAP_TRIGGER");
    }
    if (!trig || GetFileAttributesA(trig) == INVALID_FILE_ATTRIBUTES)
        return;
    f = fopen(trig, "rb");
    if (!f)
        return;
    n = fread(path, 1, sizeof path - 1, f);
    fclose(f);
    while (n && (path[n - 1] == '\n' || path[n - 1] == '\r' || path[n - 1] == ' '))
        n--;
    path[n] = 0;
    DeleteFileA(trig);
    if (n) {
        const char *seq = getenv("RECOMP_SNAP_SEQ");
        if (seq && atoi(seq) > 0 && !s_seq_want) {
            snprintf(s_seq_base, sizeof s_seq_base, "%s", path);
            if (n > 4 && !_stricmp(s_seq_base + n - 4, ".bmp"))
                s_seq_base[n - 4] = 0;
            s_seq_want = atoi(seq) > 64 ? 64 : atoi(seq);
            s_seq_have = 0;
            return;
        }
        /* Shared frames (PR #26) never reach the CPU copy: what the window
         * shows is the only current picture then. */
        if ((getenv("RECOMP_SNAP_PRESENTED") || (LONG)GetTickCount() - s_sh_tick < 500)
            && gpu_present_active()) {
            gpu_present_capture(path);    /* what the window shows */
            return;
        }
        s_dump_quiet = 1;
        xbox_FramebufferDumpBmp(path);
        s_dump_quiet = 0;
    }
}

void xbox_FramebufferSnapshot(const char *path)
{
    char bmp[MAX_PATH];
    size_t n = strlen(path);
    if (gpu_present_active()) {
        gpu_present_capture(path);      /* PNG for a .png path, on its own thread */
        return;
    }
    /* without the presenter only the BMP dump: a .png path gets .bmp */
    snprintf(bmp, sizeof bmp, "%s", path);
    if (n > 4 && n < sizeof bmp && !_stricmp(bmp + n - 4, ".png"))
        memcpy(bmp + n - 4, ".bmp", 4);
    s_dump_quiet = 1;
    xbox_FramebufferDumpBmp(bmp);
    s_dump_quiet = 0;
}

/* GDI fallback: the frame letterboxed into the client area, like the D3D11
 * presenter; the borders are cleared when the size changes. */
static void gdi_blit(HWND hwnd, HDC hdc, const BITMAPINFO *bi)
{
    static LONG lw, lh;
    RECT c;
    LONG cw, ch, w, h;
    GetClientRect(hwnd, &c);
    cw = c.right - c.left; ch = c.bottom - c.top;
    if (cw <= 0 || ch <= 0)
        return;
    if (cw != lw || ch != lh) {
        FillRect(hdc, &c, (HBRUSH)GetStockObject(BLACK_BRUSH));
        lw = cw; lh = ch;
    }
    if ((long long)cw * s_fb_height <= (long long)ch * s_fb_width) {
        w = cw; h = (LONG)((long long)cw * s_fb_height / s_fb_width);
    } else {
        h = ch; w = (LONG)((long long)ch * s_fb_width / s_fb_height);
    }
    SetStretchBltMode(hdc, HALFTONE);
    SetBrushOrgEx(hdc, 0, 0, NULL);     /* HALFTONE wants it after the mode */
    StretchDIBits(hdc, (cw - w) / 2, (ch - h) / 2, w, h,
                  0, 0, (int)s_fb_width, (int)s_fb_height,
                  s_rgb, bi, DIB_RGB_COLORS, SRCCOPY);
}

/* The converted frame in s_rgb, on screen: D3D11 when it is up (which waits
 * for vsync, so returns 1 when the loop is already paced), else GDI. */
static int fb_show(HWND hwnd, HDC hdc, const BITMAPINFO *bi)
{
    if (gpu_present_active())
        return gpu_present_frame(s_rgb);
    gdi_blit(hwnd, hdc, bi);
    return 0;
}

/* Frame pacing (RECOMP_PRESENT_TIMING=auto; legacy = present when ready).
 * The strategy follows the window's display (dxgi_vblank.c), re-checked
 * twice a second (present_cadence.h):
 *   lock       fixed 60/120/240 Hz: the vblank grid is locked to the
 *              display; each frame is presented for its own refresh;
 *   timed      variable refresh (or nothing known): each frame at its
 *              vblank + 12 ms, so the frames reach the display 1/60 s apart
 *              and a VRR display refreshes evenly at their rate;
 *   timed-odd  fixed, not a multiple of 60 (144, 165 Hz): as timed; even
 *              cadence is impossible there and the log and overlay say so.
 * On-glass times (GetFrameStatistics) are fed back to the pacer, which
 * raises its depth or lead when frames miss. Flip model only. */
static void pacing_probe(uint64_t now)
{
    pc_display d;
    double hz = 0.0;
    int exact = 0, vrr = -1, strat;
    if (s_pstrat >= 0 && now < s_pprobe)
        return;
    s_pprobe = now + 500000000ull;
    memset(&d, 0, sizeof d);
    if (gpu_present_flip_model() && xbox_DxgiVblankDisplay(&hz, &exact, &vrr) && vrr >= 0) {
        d.refresh_hz = hz;
        d.vrr = vrr == 1;
        d.min_hz = d.vrr ? 48.0 : hz;
    }   /* fixed or variable not known yet: no rate, so timed (never a lock on a guess) */
    strat = gpu_present_flip_model() ? pc_pick(&d, pc_setting(getenv("RECOMP_PRESENT_TIMING")))
                                     : PC_LEGACY;
    if (strat == s_pstrat && vrr == s_pvrr && (int)(hz * 100.0) == (int)(s_phz * 100.0))
        return;
    s_pstrat = strat; s_pvrr = vrr; s_phz = hz;
    pc_pacer_init(&s_pacer, strat, &d, 5000000ull, 12000000ull, 1);
    s_g_slips0 = s_g_lates0 = 0;
    fprintf(stderr, "[PACING] presenting: %s (display %.2f Hz, %s)\n", pc_strategy_name(strat), hz,
            vrr == 1 ? "variable refresh" : vrr == 0 ? "fixed refresh" : "refresh kind not known yet");
    s_odd_since = strat == PC_TIMED_ODD && vrr == 0 ? now : 0;
}

/* The uneven-rate warning, once the display has been fixed-rate (no VRR)
 * for 20 s: a G-Sync/FreeSync display reads as fixed until it takes the
 * game's presents -- in a menu, behind another window -- and was warned
 * about at start. */
static int pacing_uneven_now(uint64_t now)
{
    if (!s_odd_since || now - s_odd_since < 20000000000ull)
        return 0;
    if (!s_odd_warned) {
        s_odd_warned = 1;
        fprintf(stderr, "[PACING] %.0f Hz display without VRR: 60 FPS cannot be shown evenly."
                " Turn on G-Sync/FreeSync, or use 60/120/240 Hz.\n", s_phz);
    }
    return 1;
}

/* Present one frame paced -- CPU pixels px, or shared texture tex (px
 * NULL) -- w x h, whose vblank was vbl (ms) and which was published at
 * arr_ns; 0 when nothing was shown. */
static int pacing_present_frame(const uint32_t *px, int tex, uint32_t w, uint32_t h, double vbl,
                                uint64_t arr_ns)
{
    pc_aim aim;
    uint64_t now = gpu_present_now_ns(), g;
    uint32_t pc;
    int r;
    memset(&aim, 0, sizeof aim);
    pacing_probe(now);
    if (s_pstrat > PC_LEGACY && vbl > 0.0) {
        /* How late the frame came, from its publish: measured when the
         * window thread got to it instead, a long lead (the thread waiting
         * for an earlier frame's time) read as lateness and raised the lead
         * further -- to its 33 ms cap after a single hitch. */
        double lag = (double)(arr_ns && arr_ns <= now ? arr_ns : now) / 1e6 - vbl;
        if (lag < s_lag_min) s_lag_min = lag;
        if (lag > s_lag_max) s_lag_max = lag;
        if (s_nlags < 128 && lag >= 0.0 && lag < 200.0)
            s_lags[s_nlags++] = (float)lag;
        pc_pacer_aim(&s_pacer, (uint64_t)(vbl * 1e6), now, &aim);
        if (aim.at_ns && now >= aim.at_ns)
            s_p_late++;
        if (aim.at_ns > now + 100000000ull)   /* never park a frame */
            aim.at_ns = 0;
    }
    r = px ? gpu_present_frame_at(px, w, h, 1, aim.at_ns)
           : gpu_present_shared_at(tex, w, h, 1, aim.at_ns);
    {
        uint64_t t = gpu_present_now_ns();
        if (s_p_prev && t > s_p_prev && (double)(t - s_p_prev) / 1e6 > 25.0
            && s_pstrat > PC_LEGACY && getenv("RECOMP_FRAME_STATS")) {
            /* A present over 25 ms after the last: where this one's time went,
             * and how late its frame was picked up (at most 2 lines a second). */
            static uint64_t said;
            static int n;
            double st[5];
            if (t - said > 1000000000ull) { said = t; n = 0; }
            if (n++ < 2) {
                gpu_present_last_steps(st);
                fprintf(stderr, "[PRESENT-SLOW] %.1f ms since the last present: hand-over %.1f, latency wait %.1f,"
                        " upload+draw %.1f, wait for its time %.1f, Present %.1f ms;"
                        " frame %.1f ms after its vblank, aimed at vblank+%.1f, lead %.1f\n",
                        (double)(t - s_p_prev) / 1e6, px ? 0.0 : st[4], st[0], st[1], st[2], st[3],
                        vbl > 0.0 ? (double)now / 1e6 - vbl : -1.0,
                        aim.at_ns && vbl > 0.0 ? (double)aim.at_ns / 1e6 - vbl : -1.0,
                        s_pacer.lead_ns / 1e6);
            }
        }
        if (s_p_prev && t > s_p_prev) {
            double iv = (double)(t - s_p_prev) / 1e6;
            if (iv < 50.0) {
                if (iv < s_p_min) s_p_min = iv;
                if (iv > s_p_max) s_p_max = iv;
            }
        }
        s_p_prev = t;
    }
    if (r && s_pstrat > PC_LEGACY) {
        PcAimRec *a = &s_paims[s_paim_n++ % 8];
        a->count = gpu_present_last_count();
        a->aim = aim;
    }
    if (gpu_present_glass(&pc, &g) && pc != s_glass_count) {
        uint32_t i;
        for (i = 0; i < 8; i++)
            if (s_paims[i].count == pc) {
                pc_pacer_glass(&s_pacer, &s_paims[i].aim, g);
                break;
            }
        if (s_glass_prev && pc == s_glass_count + 1 && g > s_glass_prev) {
            double iv = (double)(g - s_glass_prev) / 1e6;
            s_g_shown++;
            if (iv > s_g_max) s_g_max = iv;
            if (iv < s_g_min) s_g_min = iv;
            if (iv > 1.5 * 1000.0 / 60.0)
                s_g_long++;
        }
        s_glass_count = pc;
        s_glass_prev = g;
    }
    return r;
}

static int pacing_present(LONG k)
{
    gpu_present_overlay(NULL, 0, 0, 0, 0);       /* drawn into the pixels instead */
    return pacing_present_frame(s_hi[k], -1, s_hi_w[k], s_hi_h[k], s_hi_vbl[k], s_hi_arr[k]);
}

/* Frames published as shared textures (the renderer copied them on the GPU,
 * gpu_present.c): a queue the window thread empties, showing the newest
 * and handing the others back. */
typedef struct { int tex; uint32_t w, h; double vbl; uint64_t arr; } ShFrame;
#define SHQ 32       /* frame rates above 60 publish several per tick */
static ShFrame       s_shq[SHQ];
static volatile LONG s_shq_head, s_shq_tail;

void xbox_FramebufferPublishShared(int tex, uint32_t w, uint32_t h, double vblank_ms)
{
    LONG t = s_shq_tail;
    ShFrame *f = &s_shq[t % SHQ];
    f->tex = tex; f->w = w; f->h = h; f->vbl = vblank_ms;
    f->arr = gpu_present_now_ns();
    InterlockedExchange(&s_shq_tail, t + 1);
    InterlockedExchange(&s_sh_tick, (LONG)GetTickCount());
    if (s_hi_event)
        SetEvent(s_hi_event);
}

/* A shared frame the renderer will not publish (a game frame between the
 * points of a high-FPS grid): handed straight back. */
void xbox_FramebufferSharedRelease(int i)
{
    /* Through the queue: the window thread hands it back in order (D3D11's
     * device is the window thread's; the keyed mutex is not touched from
     * the renderer's threads). */
    xbox_FramebufferPublishShared(i, 0, 0, -1.0);
}

/* The renderer, before copying a frame into shared texture i: 1 = it is
 * free (handed back) and now the renderer's. */
int xbox_FramebufferSharedClaim(int i)
{
    return gpu_present_shared_claim(i);
}

int xbox_FramebufferSharedMake(uint32_t w, uint32_t h, void *handles[20], uint8_t luid[8])
{
    if (!gpu_present_active())
        return 0;
    /* Frames queued for the old textures are not shown (their indices name
     * the new ones, which no frame has been copied into yet). */
    InterlockedExchange(&s_shq_head, InterlockedCompareExchange(&s_shq_tail, 0, 0));
    return gpu_present_shared_make(w, h, handles, luid);
}

/* The F3 counter as its own small box for a shared frame (the pixel path
 * draws it into the frame): fps_overlay_draw's box and text, alone. */
static void overlay_box_for(uint32_t frame_h)
{
    static uint32_t *box;
    static size_t cap;
    char text[48];
    int sc = (int)(frame_h / 240u), len, i, x, y, bw, bh;
    if (!fps_overlay_on()) {
        gpu_present_overlay(NULL, 0, 0, 0, 0);
        return;
    }
    memcpy(text, s_overlay_text, sizeof text);
    text[sizeof text - 1] = 0;
    len = (int)strlen(text);
    if (sc < 2) sc = 2;
    bw = (len * 6 + 2) * sc; bh = 10 * sc;
    if (!len || (size_t)bw * bh > cap) {
        free(box);
        cap = len ? (size_t)bw * bh : 0;
        box = cap ? (uint32_t *)malloc(cap * 4) : NULL;
        if (!box) { cap = 0; gpu_present_overlay(NULL, 0, 0, 0, 0); return; }
    }
    memset(box, 0, (size_t)bw * bh * 4);
    for (i = 0; i < len; i++) {
        const unsigned char *g = glyph(text[i]);
        int r, cx, gx = (i * 6 + 1) * sc, gy = sc + sc / 2;
        if (!g)
            continue;
        for (r = 0; r < 7; r++)
            for (cx = 0; cx < 5; cx++)
                if (g[r] & (0x10 >> cx))
                    for (y = gy + r * sc; y < gy + (r + 1) * sc && y < bh; y++)
                        for (x = gx + cx * sc; x < gx + (cx + 1) * sc && x < bw; x++)
                            box[(size_t)y * bw + x] = 0xFFFFFF;
    }
    gpu_present_overlay(box, (uint32_t)bw, (uint32_t)bh, (uint32_t)(sc * 3), (uint32_t)(sc * 3));
}

/* The settings menu (xbox_FramebufferMenu) for a shared frame: painted into
 * a box of the panel's size and shown as the overlay (in place of the F3
 * box while it is open). 1 when the menu is up. */
static int menu_box_for(uint32_t fw, uint32_t fh)
{
    static uint32_t *box;
    static size_t cap;
    int r[4];
    if (!menu_paint(NULL, 0, 0, 0, 0, fw, fh, 1, r) || r[2] <= 0 || r[3] <= 0)
        return 0;
    if ((size_t)r[2] * r[3] > cap) {
        free(box);
        cap = (size_t)r[2] * r[3];
        if (!(box = (uint32_t *)malloc(cap * 4))) { cap = 0; return 0; }
    }
    menu_paint(box, (uint32_t)r[2], (uint32_t)r[3], r[0], r[1], fw, fh, 1, NULL);
    gpu_present_overlay(box, (uint32_t)r[2], (uint32_t)r[3], (uint32_t)r[0], (uint32_t)r[1]);
    return 1;
}

/* The window loop's shared branch: 1 when a shared frame was handled.
 * Frames are shown in turn while each newer one's own time is still ahead
 * (pc_pacer_skip): a timed lead over a refresh queues the next frame before
 * this one is shown, and showing only the newest dropped every other frame.
 * More than two waiting: behind, the older ones go (the renderer has four
 * textures and must not wait for one). */
/* RECOMP_FPS above 60 or 0 (unlimited, docs/HIGH-FPS.md in the title):
 * the renderer publishes several frames per 60 Hz tick, stamped k/K of the
 * tick apart; each is presented at its own stamp + 12 ms, bypassing the
 * pacer (which spaces presents a display refresh apart). */
static int hf_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *f = getenv("RECOMP_FPS");
        on = f && *f && atoi(f) != 60;
    }
    return on;
}

static int shared_present_pending(void)
{
    LONG h = s_shq_head, t = InterlockedCompareExchange(&s_shq_tail, 0, 0);
    ShFrame f;
    if (h == t)
        return 0;
    if (hf_on()) {
        /* RECOMP_HF_LEAD=<ms> (default 12): how long after its stamp an
         * image is shown -- the images of a tick are rendered one after the
         * other after the tick's own frame, so the last ones need longer. */
        static uint64_t lead = 0;
        uint64_t now = gpu_present_now_ns(), at;
        if (!lead) {
            const char *e = getenv("RECOMP_HF_LEAD");
            lead = (uint64_t)((e && *e ? atof(e) : 12.0) * 1e6);
            if (lead < 1000000ull) lead = 1000000ull;
        }
        if (t - h > SHQ)
            h = t - SHQ;
        while (h != t && s_shq[h % SHQ].vbl < 0.0)            /* released, not to be shown */
            gpu_present_shared_retire(s_shq[h++ % SHQ].tex);
        if (h == t) {
            InterlockedExchange(&s_shq_head, h);
            return 0;
        }
        while (t - h > 1 && (s_shq[(h + 1) % SHQ].vbl < 0.0
                            || (uint64_t)(s_shq[(h + 1) % SHQ].vbl * 1e6) + lead <= now))
            gpu_present_shared_retire(s_shq[h++ % SHQ].tex);   /* its successor is due: skip it */
        f = s_shq[h % SHQ];
        InterlockedExchange(&s_shq_head, h + 1);
        if (!menu_box_for(f.w, f.h))
            overlay_box_for(f.h);
        at = (uint64_t)(f.vbl * 1e6) + lead;
        if (at > now + 100000000ull || at <= now)
            at = 0;
        s_pres_shown++;
        InterlockedIncrement(&s_tot_shown);
        if (!gpu_present_shared_at(f.tex, f.w, f.h, 1, at)) {
            /* Not shown (size changed, hand-over timed out): hand it back
             * anyway, or the renderer waits on it next time round. */
            gpu_present_shared_retire(f.tex);
            Sleep(1);
        }
        s_pres_loops++;
        InterlockedIncrement(&s_tot_loops);
        {
            static uint64_t prev;
            uint64_t t2 = gpu_present_now_ns();
            if (prev && t2 - prev > 50000000ull && getenv("RECOMP_FPS_STATS"))
                fprintf(stderr, "[PRESENT] high-FPS present loop stalled %.0f ms (queue %ld)\n",
                        (double)(t2 - prev) / 1e6, (long)(t - h));
            prev = t2;
        }
        return 1;
    }
    if (t - h > SHQ)
        h = t - SHQ;                          /* lost entries: none to hand back */
    while (t - h > 1                          /* older ones: hand them back */
           && (t - h > 2 || s_pstrat < 0
               || pc_pacer_skip(&s_pacer, (uint64_t)(s_shq[(h + 1) % SHQ].vbl * 1e6),
                                gpu_present_now_ns())))
        gpu_present_shared_retire(s_shq[h++ % SHQ].tex);
    f = s_shq[h % SHQ];
    InterlockedExchange(&s_shq_head, h + 1);
    if (!menu_box_for(f.w, f.h))
        overlay_box_for(f.h);
    s_pres_shown++;
    InterlockedIncrement(&s_tot_shown);
    if (!pacing_present_frame(NULL, f.tex, f.w, f.h, f.vbl, f.arr))
        Sleep(1);
    s_pres_loops++;
    InterlockedIncrement(&s_tot_loops);
    return 1;
}

/* Once a second with RECOMP_FRAME_STATS: what reached the glass. */
static void pacing_second(void)
{
    static int calm;
    if (s_pstrat < 0)
        return;
    /* The timed strategies' lead follows how late frames really come: the
     * frame's way from its tick to here (update, render, the GPU executor,
     * the readback) took 11-15 ms on the dev PC in a race, against a 12 ms
     * lead, and a frame past its aim is shown when it comes: its arrival
     * jitter went to the display (presents 14.6-19 ms apart under VRR).
     * The lead is the second's 90th-percentile lateness plus 2 ms (12..33):
     * raised at once, lowered 1 ms every 2 s -- a load's late frames do
     * not leave the race's latency raised for long. */
    if ((s_pstrat == PC_TIMED || s_pstrat == PC_TIMED_ODD) && s_nlags >= 10) {
        static int down;
        float sorted[128], want;
        int i, j;
        uint64_t w;
        for (i = 0; i < s_nlags; i++) {             /* insertion sort, <= 128 */
            float v = s_lags[i];
            for (j = i; j > 0 && sorted[j - 1] > v; j--)
                sorted[j] = sorted[j - 1];
            sorted[j] = v;
        }
        want = sorted[(s_nlags * 9) / 10] + 2.0f;
        if (want < 12.0f) want = 12.0f;
        if (want > 33.0f) want = 33.0f;
        w = (uint64_t)(want * 1e6f);
        if (w > s_pacer.lead_ns) {
            s_pacer.lead_ns = w;
            down = 0;
        } else if (w + 1000000ull <= s_pacer.lead_ns && ++down >= 2) {
            s_pacer.lead_ns -= 1000000ull;
            down = 0;
        }
    }
    s_nlags = 0;
    if (getenv("RECOMP_FRAME_STATS"))
        fprintf(stderr, "[GLASS] %s %.2f Hz %s | shown %d, on-glass interval %.1f-%.1f ms,"
                " over 25 ms %d | presents %.1f-%.1f ms | vblank->frame %.1f-%.1f ms, past its aim %d, lead %.0f ms | slips %u, lates %u\n",
                pc_strategy_name(s_pstrat), s_phz,
                s_pvrr == 1 ? "VRR" : s_pvrr == 0 ? "fixed" : "?", s_g_shown,
                s_g_shown ? s_g_min : 0.0, s_g_max, s_g_long,
                s_p_max > 0 ? s_p_min : 0.0, s_p_max,
                s_lag_max > 0 ? s_lag_min : 0.0, s_lag_max, s_p_late, s_pacer.lead_ns / 1e6,
                s_pacer.slips_all - s_g_slips0, s_pacer.lates_all - s_g_lates0);
    s_g_slips0 = s_pacer.slips_all;
    s_g_lates0 = s_pacer.lates_all;
    s_g_shown = s_g_long = 0;
    s_g_max = 0.0;
    s_g_min = 1e9;
    s_p_max = 0.0;
    s_p_min = 1e9;
    s_lag_max = 0.0;
    s_lag_min = 1e9;
    s_p_late = 0;
}

/* The work area of monitor n: 1 = the primary, then the others in the
 * order EnumDisplayMonitors lists them. 0 when there is no such monitor. */
typedef struct { int want, seen; RECT work; int found; } MonPick;

static BOOL CALLBACK monitor_pick_cb(HMONITOR m, HDC dc, LPRECT r, LPARAM lp)
{
    MonPick *p = (MonPick *)lp;
    MONITORINFO mi;
    (void)dc; (void)r;
    mi.cbSize = sizeof mi;
    if (!GetMonitorInfoA(m, &mi) || (mi.dwFlags & MONITORINFOF_PRIMARY))
        return TRUE;                    /* the primary is number 1 */
    if (++p->seen + 1 == p->want) {
        p->work = mi.rcWork;
        p->found = 1;
        return FALSE;
    }
    return TRUE;
}

static int monitor_work_area(int n, RECT *out)
{
    MonPick p;
    memset(&p, 0, sizeof p);
    p.want = n;
    if (n == 1) {
        POINT o = {0, 0};
        MONITORINFO mi;
        mi.cbSize = sizeof mi;
        if (!GetMonitorInfoA(MonitorFromPoint(o, MONITOR_DEFAULTTOPRIMARY), &mi))
            return 0;
        *out = mi.rcWork;
        return 1;
    }
    EnumDisplayMonitors(NULL, NULL, monitor_pick_cb, (LPARAM)&p);
    if (p.found)
        *out = p.work;
    return p.found;
}

static DWORD WINAPI fb_thread(LPVOID unused)
{
    HWND hwnd;
    HDC hdc;
    BITMAPINFO bi;
    RECT r;
    int fb_pinned, behind = 0, on_monitor = 0;

    (void)unused;

    {
        WNDCLASSA wc;
        memset(&wc, 0, sizeof(wc));
        wc.lpfnWndProc   = fb_wndproc;
        wc.hInstance     = GetModuleHandleA(NULL);
        wc.hCursor       = LoadCursorA(NULL, IDC_ARROW);
        wc.lpszClassName = "XboxRecompFramebuffer";
        RegisterClassA(&wc);
    }
    {
        /* RECOMP_WINDOW_SCALE (default 2): the client area is the frame times
         * this, made smaller until the window fits the desktop work area;
         * centred on it. The window can be resized freely afterwards. */
        /* Default: the internal resolution's scale (RECOMP_RES, e.g. 1080 =
         * x2.25), else 2 -- stepped down by quarters until it fits. */
        const char *e = getenv("RECOMP_WINDOW_SCALE"), *res = getenv("RECOMP_RES");
        double scale = 2.0, rv = res ? atof(res) : 0;
        RECT work;
        if (e && atof(e) > 0)
            scale = atof(e);
        else if (rv >= 240)
            scale = rv / 480.0;
        else if (rv >= 1.0 && rv <= 8.0)
            scale = rv;
        if (!SystemParametersInfoA(SPI_GETWORKAREA, 0, &work, 0)) {
            work.left = work.top = 0; work.right = 1920; work.bottom = 1080;
        }
        {   /* RECOMP_WINDOW_MONITOR=<n>: on monitor n (1 = the primary, 2 =
             * the next one Windows lists ...), centred in its work area --
             * scripted test runs put the window on a second screen. */
            const char *mn = getenv("RECOMP_WINDOW_MONITOR");
            RECT mw;
            if (mn && atoi(mn) >= 1 && monitor_work_area(atoi(mn), &mw)) {
                work = mw;
                on_monitor = 1;
            }
        }
        for (;; scale -= 0.25) {
            r.left = 0; r.top = 0;
            {   /* RECOMP_ASPECT: the window has the renderer's frame shape */
                const char *ws = getenv("RECOMP_ASPECT");
                double aspect_x = (ws && atof(ws) > 4.0 / 3.0 + 0.01) ? atof(ws) * 3.0 / 4.0 : 1.0;
                r.right = (LONG)((double)s_fb_width * aspect_x * (scale > 1.0 ? scale : 1.0) + 0.5);
            }
            r.bottom = (LONG)((double)s_fb_height * (scale > 1.0 ? scale : 1.0) + 0.5);
            AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
            if (scale <= 1.0 || (r.right - r.left <= work.right - work.left
                                 && r.bottom - r.top <= work.bottom - work.top))
                break;
        }
        /* RECOMP_WINDOW_BEHIND=1 (scripted test runs): shown without taking
         * the focus, behind the other windows -- not minimized, so it keeps
         * rendering and presenting. */
        behind = getenv("RECOMP_WINDOW_BEHIND") && getenv("RECOMP_WINDOW_BEHIND")[0] != '0';
        hwnd = CreateWindowExA(0, "XboxRecompFramebuffer", "Xbox Recomp - Framebuffer",
                               WS_OVERLAPPEDWINDOW | (behind ? 0 : WS_VISIBLE),
                               work.left + ((work.right - work.left) - (r.right - r.left)) / 2,
                               work.top + ((work.bottom - work.top) - (r.bottom - r.top)) / 2,
                               r.right - r.left, r.bottom - r.top,
                               NULL, NULL, GetModuleHandleA(NULL), NULL);
    }
    if (!hwnd) {
        InterlockedExchange(&s_fb_running, 0);
        return 0;
    }
    if (behind) {
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        /* behind the other windows -- unless it has a monitor of its own
         * (RECOMP_WINDOW_MONITOR), where it is meant to be watched */
        if (!on_monitor)
            SetWindowPos(hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    hdc = GetDC(hwnd);
    s_fb_hwnd = hwnd;
    {
        /* RECOMP_FULLSCREEN=1: start in borderless fullscreen (F11 /
         * Alt+Enter still toggle) -- the launcher's "Fullscreen" box. */
        const char *fs = getenv("RECOMP_FULLSCREEN");
        if (fs && *fs && *fs != '0')
            fb_toggle_fullscreen(hwnd);
    }

    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize        = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth       = (LONG)s_fb_width;
    bi.bmiHeader.biHeight      = -(LONG)s_fb_height;   /* top-down */
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    s_rgb = (uint32_t *)calloc((size_t)s_fb_width * s_fb_height, 4);
    /* A window pinned to one address shows that memory and nothing else. */
    fb_pinned = getenv("RECOMP_FB_VA") != NULL;

    fprintf(stderr, "  [FBWIN] framebuffer window open (%ux%u)\n",
            s_fb_width, s_fb_height);
    if (gpu_present_enabled() && gpu_present_init(hwnd, s_fb_width, s_fb_height)
        && gpu_present_flip_model())
        xbox_DxgiVblankStart(hwnd);
    if (!s_hi_event)
        s_hi_event = CreateEventA(NULL, FALSE, FALSE, NULL);

    while (InterlockedCompareExchange(&s_fb_running, 1, 1)) {
        MSG msg;
        int paced = 0;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        {
            RECT cr;
            if (!IsIconic(hwnd) && GetClientRect(hwnd, &cr)) {
                InterlockedExchange(&s_client_w, cr.right - cr.left);
                InterlockedExchange(&s_client_h, cr.bottom - cr.top);
            }
        }
        if (gpu_present_active() && ((LONG)GetTickCount() - s_sh_tick < 500
                                     || s_shq_head != InterlockedCompareExchange(&s_shq_tail, 0, 0))) {
            /* Shared frames (the renderer copies each one into a texture
             * of ours on the GPU): no pixels cross the CPU. Also while any
             * are still queued: after the window thread was held (a window
             * drag's modal loop) the renderer, finding none handed back,
             * fell back to readback images -- serving only those left the
             * queued textures with us for good (high FPS stuck at 60). */
            if (!shared_present_pending()) {
                MsgWaitForMultipleObjects(1, &s_hi_event, FALSE, 20, QS_ALLINPUT);
                if (!shared_present_pending())
                    goto window_tail;
            }
        } else if (gpu_present_active() && (s_hi_mid & 4 || s_hi_have)
            && (LONG)GetTickCount() - s_hi_tick < 500) {
            /* The backend's own image (full resolution), each new frame
             * presented once, as soon as it is published: wait for the next
             * (or for window messages) instead of re-presenting the same
             * one. Gamma is applied by the presenter's shader. */
            if (!hi_acquire()) {
                MsgWaitForMultipleObjects(1, &s_hi_event, FALSE, 20, QS_ALLINPUT);
                if (!hi_acquire())
                    goto window_tail;
            }
            {
                LONG k = s_hi_front;
                double tw0 = pres_now_ms(), tw1;
                fps_overlay_draw(s_hi[k], s_hi_w[k], s_hi_h[k]);
                menu_draw(s_hi[k], s_hi_w[k], s_hi_h[k]);
                if (s_seq_want)
                    seq_frame(s_hi[k], s_hi_w[k], s_hi_h[k]);
                tw1 = pres_now_ms();
                s_pres_shown++;
                InterlockedIncrement(&s_tot_shown);
                if (!pacing_present(k))
                    Sleep(16);
                s_pres_loops++;
                InterlockedIncrement(&s_tot_loops);
                s_pres_work += tw1 - tw0;
                if (tw1 - tw0 > s_pres_work_max) s_pres_work_max = tw1 - tw0;
                s_pres_present += pres_now_ms() - tw1;
            }
            if (s_present_idx >= 0 && s_rgb && s_present[s_present_idx])
                memcpy(s_rgb, s_present[s_present_idx], (size_t)s_fb_width * s_fb_height * 4);
        } else if (s_present_idx >= 0 && s_rgb) {
            /* A finished frame, published by the flip. Copied into s_rgb so
             * the dump path and GDI see one consistent image even if the
             * next flip lands mid-blit. */
            LONG idx = s_present_idx;
            if (s_present[idx])
                memcpy(s_rgb, s_present[idx],
                       (size_t)s_fb_width * s_fb_height * 4);
            xbox_FramebufferApplyGamma(s_rgb, (size_t)s_fb_width * s_fb_height);
            if (gpu_present_active()) {
                fps_overlay_draw(s_rgb, s_fb_width, s_fb_height);
                menu_draw(s_rgb, s_fb_width, s_fb_height);
                if (!gpu_present_frame_size(s_rgb, s_fb_width, s_fb_height))  /* vsync-paced, unless occluded */
                    Sleep(16);
            }
            else
                gdi_blit(hwnd, hdc, &bi);
        } else if (s_fb_va && s_fb_pitch && s_rgb) {
            /* No flip yet, or pinned with RECOMP_FB_VA: read guest memory as
             * before, which is also what a title that never flips needs. */
            const uint8_t *src =
                (const uint8_t *)((uintptr_t)s_fb_va + xbox_GetMemoryOffset());
            fb_convert(src, s_fb_pitch / s_fb_width);
            xbox_FramebufferApplyGamma(s_rgb, (size_t)s_fb_width * s_fb_height);
            if (gpu_present_active()) {
                if (!gpu_present_frame_size(s_rgb, s_fb_width, s_fb_height))
                    Sleep(16);
            } else
                gdi_blit(hwnd, hdc, &bi);
        }
    window_tail:
        {
            /* One dump a few seconds in, so the title has had time to render
             * something rather than catching the first blank frame.
             *
             * RECOMP_FB_WINDOW_DUMP_EVERY=<frames> dumps repeatedly instead.
             * This window follows the address AvSetDisplayMode gave, which is
             * what the CRTC scans and therefore what a person sees; the
             * pushbuffer executor's own dump follows its draw surface. With
             * double buffering those are different buffers, and measuring
             * progress from the executor's dump reports a blank screen while
             * the window is showing the title's logo. Ask the window. */
            const char *dump = getenv("RECOMP_FB_DUMP");
            const char *every = getenv("RECOMP_FB_WINDOW_DUMP_EVERY");
            static int frames;
            int period = every ? atoi(every) : 0;
            frames++;
            if (dump && period > 0) {
                if (frames % period == 0)
                    xbox_FramebufferDumpBmp(dump);
            } else if (dump && frames == 600) {
                xbox_FramebufferDumpBmp(dump);
            }
        }
        {
            static DWORD t0;
            static LONG f0;
            DWORD now = GetTickCount();
            if (now - t0 >= 1000) {
                LONG f = s_flips, shown = s_pres_shown;
                wchar_t tb[128];
                present_second(t0 ? f - f0 : 0, s_pres_shown, s_pres_loops, s_pres_work,
                               s_pres_work_max, s_pres_present);
                s_pres_shown = s_pres_loops = 0;
                s_pres_work = s_pres_work_max = s_pres_present = 0;
                /* FPS = the game's frames (60); above 60 (RECOMP_FPS) the
                 * frames reaching the window are added as "shown". */
                if (hf_on())
                    _snwprintf(tb, 127, L"%ls | FPS: %.1f | draws: %ld | shown: %ld", s_title,
                               t0 ? (f - f0) * 1000.0 / (now - t0) : 0.0, (long)s_frame_draws,
                               (long)shown);
                else
                    _snwprintf(tb, 127, L"%ls | FPS: %.1f | draws: %ld", s_title,
                               t0 ? (f - f0) * 1000.0 / (now - t0) : 0.0,
                               (long)s_frame_draws);
                tb[127] = 0;
                SetWindowTextW(hwnd, tb);
                t0 = now; f0 = f;
            }
        }
        snap_trigger_poll();
        if (!gpu_present_active())
            Sleep(16);                    /* D3D11 present waits for vsync */
    }

    gpu_present_shutdown();
    ReleaseDC(hwnd, hdc);
    DestroyWindow(hwnd);
    free(s_rgb);
    s_rgb = NULL;
    free(s_pvideo_source);
    s_pvideo_source = NULL;
    return 0;
}

void xbox_FramebufferWindowStart(void)
{
    HANDLE th;

    if (!getenv("RECOMP_FB_WINDOW"))
        return;
    if (InterlockedCompareExchange(&s_fb_running, 1, 0) != 0)
        return;
    th = CreateThread(NULL, 0, fb_thread, NULL, 0, NULL);
    if (th)
        CloseHandle(th);
    else
        InterlockedExchange(&s_fb_running, 0);
}

#endif /* _WIN32: POSIX hosts get the SDL2 window in fb_present_sdl.c */
