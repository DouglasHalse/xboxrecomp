/* On-screen controls for Android -- see touch_pad.h.
 *
 * A port of the "gamepad" touch overlay from LibertyRecompAndroid
 * (glue/rexglue-sdk-main/gta4-recomp/src/input/gamepad_touch_overlay.cpp): the
 * same geometry formulas, the same colours and alphas, the same hit rules, the
 * same floating sticks and dead zone, and the same rule that the overlay only
 * exists while the last input was a touch on the screen.
 *
 * Differences, all of them ours:
 *   - drawn with SDL in window pixels rather than with ImGui in logical ones, so
 *     the pad sits on the glass and not inside the letterboxed frame;
 *   - the pad state reaches the title through the XID report the USB gamepad
 *     path builds (xbox_pad_override), so the guest reads it exactly like a
 *     physical controller;
 *   - fingers arrive as SDL_FINGER* events from the presenter's event loop
 *     rather than being re-read from SDL's touch-device list every frame;
 *   - the D-pad is one zone that a held finger slides across, so diagonals
 *     (down+left) are reachable with one thumb, as on the console pad.
 */
#include "touch_pad.h"
#include "touch_pad_policy.h"
#include "touch_pad_dpad.h"

#if defined(__ANDROID__)

#include <android/log.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../usb/usb_gamepad.h"   /* xbox_pad_override */

/* Diagnostics go to logcat directly: this file runs on the presenter thread,
 * whose stderr does not survive the port's log pipe, and "did a controller get
 * detected" is exactly the thing that needs to be observable on a phone. */
#define TLOG(...) __android_log_print(ANDROID_LOG_INFO, "SSX3TOUCH", __VA_ARGS__)

/* ---- the look, from gamepad_touch_overlay.cpp ------------------------- */

#define FILL_R   90
#define FILL_G   90
#define FILL_B   90
#define FILL_A   72

#define HELD_R  225
#define HELD_G  225
#define HELD_B  225
#define HELD_A  140

#define RING_R  235
#define RING_G  235
#define RING_B  235
#define RING_A  150

#define LABEL_R 230
#define LABEL_G 230
#define LABEL_B 230
#define LABEL_A 150

#define KNOB_R  225
#define KNOB_G  225
#define KNOB_B  225
#define KNOB_A  130

/* Face buttons carry their letter colour, as the original does. */
#define FACE_A  { 110, 205,  80, 170 }
#define FACE_B  { 235,  75,  70, 170 }
#define FACE_X  {  75, 145, 240, 170 }
#define FACE_Y  { 245, 205,  50, 170 }

#define SEGMENTS    48
#define MAX_FINGERS 10

/* ---- controls --------------------------------------------------------- */

enum kind { KIND_STICK, KIND_BUTTON, KIND_TRIGGER, KIND_ARROW };

enum {
    BTN_NONE = 0,
    BTN_UP, BTN_DOWN, BTN_LEFT, BTN_RIGHT,
    BTN_START, BTN_BACK,
    BTN_A, BTN_B, BTN_X, BTN_Y,
    BTN_LT, BTN_RT, BTN_HAND
};

typedef struct {
    int         kind;
    float       x, y, r;      /* window pixels; a stick's resting place */
    int         button;
    int         index;        /* stick 0/1, trigger 0/1, arrow 0..3 */
    const char *label;
    SDL_Color   label_color;
} control;

#define CONTROL_COUNT 16

static const SDL_Color kLabel = { LABEL_R, LABEL_G, LABEL_B, LABEL_A };
static const float     kDeadZone = 0.12f;
/* An axis move smaller than this is a resting stick, not the player using it. */
#define kUseAxis 8000

/* ---- state ------------------------------------------------------------ */

static int     s_enabled;         /* the pad is installed: it may draw and report */
static int     s_mode = TOUCH_PAD_AUTO;  /* RECOMP_TOUCH_PAD: off, on or auto */
static int     s_pad_present;     /* the overlay is hidden: the last input was not a touch */
static Uint32  s_touched_ms;      /* last touch on the screen */
static Uint32  s_pad_used_ms;     /* last input that was not a touch */
static const char *const kModeName[] = { "off", "on", "auto" };
static int     s_win_w, s_win_h;

static uint8_t s_digital;
static uint8_t s_analog[8];       /* A B X Y Black White L R */
static int     s_held[CONTROL_COUNT];
/* touch_pad_collect's last geometry: the state signature it was built from. */
static unsigned long s_geom_sig;
static int     s_geom_valid;
static size_t  s_nctrl;

static float   s_stick_x[2], s_stick_y[2];
static float   s_stick_ox[2], s_stick_oy[2];
static int     s_stick_owned[2];

static touch_finger s_fingers[MAX_FINGERS];
static int     s_nfingers;
static unsigned s_buttons_logged; /* the union the trace last printed */

/* Where the face diamond was built, so its zone can be derived from a touch. */
static float   s_face_cx, s_face_cy, s_face_r;

/* The D-pad is one zone, not four buttons: a finger lands on it and then slides
 * between directions the way a thumb moves across the pad on the console, which
 * is the only way to hold a diagonal (down+left) with one thumb. Direction
 * changes are measured from where that finger landed, so a small move is
 * enough and the finger never has to reach the far arrow. Each finger on the
 * D-pad keeps its own directions (touch_pad_dpad.h), so a second finger can
 * hold a second direction and no other control can clear either. */

static SDL_Texture *s_disc;       /* white circle, tinted per use */

/* Dev-only multi-touch script. The shell `input` command has one pointer, so a
 * two-finger gesture is only reachable on a phone by pushing synthetic
 * SDL_FINGER* events through the normal event queue, which fb_present_sdl.c
 * polls and hands to touch_pad_event() like any finger.
 * RECOMP_TOUCH_SCRIPT="1500:down:0:562:759;3500:down:1:1778:969;..." -- steps
 * are <at_ms>:down|move|up:<finger id>:<x>:<y>, x/y in window pixels, times
 * from the pad coming up. Off unless set. */
#define TOUCH_SCRIPT_MAX 64

typedef struct {
    unsigned long at_ms;
    Uint32        type;
    SDL_FingerID  id;
    float         x, y;
} touch_step;

static touch_step s_tscript[TOUCH_SCRIPT_MAX];
static int        s_tscript_n = -1;

static int touch_script_parse(const char *spec)
{
    int n = 0;

    while (*spec && n < TOUCH_SCRIPT_MAX) {
        touch_step *st = &s_tscript[n];
        char kind[16] = "";
        long long id = 0;
        double x = 0.0, y = 0.0;
        unsigned long at = 0;
        int used = 0;

        if (sscanf(spec, "%lu:%15[a-z]:%lld:%lf:%lf%n",
                   &at, kind, &id, &x, &y, &used) != 5)
            break;
        if (!strcmp(kind, "down")) st->type = SDL_FINGERDOWN;
        else if (!strcmp(kind, "move")) st->type = SDL_FINGERMOTION;
        else if (!strcmp(kind, "up")) st->type = SDL_FINGERUP;
        else break;
        st->at_ms = at;
        st->id = (SDL_FingerID)id;
        st->x = (float)x;
        st->y = (float)y;
        n++;
        spec += used;
        while (*spec == ';' || *spec == ',' || *spec == ' ')
            spec++;
    }
    return n;
}

static void *touch_script_thread(void *unused)
{
    unsigned long start = SDL_GetTicks();
    int i;

    (void)unused;
    for (i = 0; i < s_tscript_n; i++) {
        unsigned long due = start + s_tscript[i].at_ms;
        SDL_Event ev;

        while ((long)(due - SDL_GetTicks()) > 0)
            SDL_Delay(10);
        while (__atomic_load_n(&s_win_w, __ATOMIC_RELAXED) <= 0 ||
               __atomic_load_n(&s_win_h, __ATOMIC_RELAXED) <= 0)
            SDL_Delay(10);
        SDL_zero(ev);
        ev.type = s_tscript[i].type;
        ev.tfinger.type = s_tscript[i].type;
        ev.tfinger.timestamp = SDL_GetTicks();
        ev.tfinger.touchId = 1;
        ev.tfinger.fingerId = s_tscript[i].id;
        ev.tfinger.x = s_tscript[i].x / (float)__atomic_load_n(&s_win_w, __ATOMIC_RELAXED);
        ev.tfinger.y = s_tscript[i].y / (float)__atomic_load_n(&s_win_h, __ATOMIC_RELAXED);
        ev.tfinger.pressure = 1.0f;
        if (!SDL_PushEvent(&ev))
            TLOG("script: push %d failed: %s", i, SDL_GetError());
        TLOG("script %lu: %s id=%lld %.0f,%.0f", s_tscript[i].at_ms,
             s_tscript[i].type == SDL_FINGERDOWN ? "down" :
             s_tscript[i].type == SDL_FINGERUP ? "up" : "move",
             (long long)s_tscript[i].id, (double)s_tscript[i].x,
             (double)s_tscript[i].y);
    }
    return NULL;
}

static void touch_script_start(void)
{
    const char *spec;
    pthread_t th;

    if (s_tscript_n >= 0)
        return;
    spec = getenv("RECOMP_TOUCH_SCRIPT");
    s_tscript_n = 0;
    if (!spec || !*spec)
        return;
    s_tscript_n = touch_script_parse(spec);
    TLOG("script of %d step(s)", s_tscript_n);
    if (s_tscript_n > 0 && pthread_create(&th, NULL, touch_script_thread, NULL) != 0) {
        TLOG("script: thread start failed");
        s_tscript_n = 0;
    }
}

/* ---- layout (identical formulas to the original) ---------------------- */

static void build_layout(control *c, float w, float h)
{
    size_t n = 0;
    /* Two columns on the left: the triggers and the stick hug the edge, the
     * D-pad sits inboard of them. tx is measured to the circle, so L and R end
     * up the same distance from their own edge. */
    float lx = 0.12f * w;
    float tx = 0.085f * w;

    memset(c, 0, sizeof(control) * CONTROL_COUNT);

    /* Sticks first. The right stick has no resting place: it appears where the
     * board-press finger lands. */
    c[n++] = (control){ KIND_STICK, tx, 0.60f * h, 0.105f * h, BTN_NONE, 0, "L", kLabel };
    c[n++] = (control){ KIND_STICK, w * 0.75f, 0.60f * h, 0.095f * h, BTN_NONE, 1, "R", kLabel };

    /* D-pad, right of the left stick. */
    {
        float dx = lx + 0.26f * h, dy = 0.80f * h, arm = 0.097f * h, dr = 0.052f * h;
        c[n++] = (control){ KIND_ARROW, dx, dy - arm, dr, BTN_UP, 0, "", kLabel };
        c[n++] = (control){ KIND_ARROW, dx, dy + arm, dr, BTN_DOWN, 1, "", kLabel };
        c[n++] = (control){ KIND_ARROW, dx - arm, dy, dr, BTN_LEFT, 2, "", kLabel };
        c[n++] = (control){ KIND_ARROW, dx + arm, dy, dr, BTN_RIGHT, 3, "", kLabel };
    }

    /* One larger trigger per side, where the trigger and bumper pair used to sit:
     * SSX 3 binds nothing to a bumper that a trigger does not already do. */
    c[n++] = (control){ KIND_TRIGGER, tx, 0.265f * h, 0.080f * h, BTN_LT, 0, "L", kLabel };

    /* A/B/X/Y diamond in the lower right, with the Xbox 360 letter colours. */
    {
        float fx = w - (lx + 0.26f * h), fy = 0.80f * h;
        float fs = 0.097f * h, fr = 0.052f * h;
        SDL_Color a = FACE_A, b = FACE_B, x = FACE_X, y = FACE_Y;
        c[n++] = (control){ KIND_BUTTON, fx, fy + fs, fr, BTN_A, 0, "A", a };
        c[n++] = (control){ KIND_BUTTON, fx + fs, fy, fr, BTN_B, 0, "B", b };
        c[n++] = (control){ KIND_BUTTON, fx - fs, fy, fr, BTN_X, 0, "X", x };
        c[n++] = (control){ KIND_BUTTON, fx, fy - fs, fr, BTN_Y, 0, "Y", y };
        s_face_cx = fx; s_face_cy = fy; s_face_r = fs;
        /* One handstand button where White and Black sat: the game gives both
         * of those buttons the same handstand, so a pair is two ways to ask for
         * one thing. */
        c[n++] = (control){ KIND_BUTTON, fx + 2.57f * fs, fy + 0.575f * fs, fr,
                            BTN_HAND, 0, "HAND", kLabel };
    }

    c[n++] = (control){ KIND_TRIGGER, w - tx, 0.265f * h, 0.080f * h, BTN_RT, 1, "R", kLabel };

    /* BACK and START in the middle of the top edge. */
    {
        float sr = 0.036f * h;
        c[n++] = (control){ KIND_BUTTON, 0.44f * w, 0.075f * h, sr, BTN_BACK, 0, "BACK", kLabel };
        c[n++] = (control){ KIND_BUTTON, 0.56f * w, 0.075f * h, sr, BTN_START, 0, "START", kLabel };
    }

    s_nctrl = n;
}

/* ---- drawing ---------------------------------------------------------- */

static SDL_Texture *disc_texture(SDL_Renderer *ren)
{
    const int size = 128;
    SDL_Surface *s;
    int x, y;
    SDL_Texture *t;

    if (s_disc)
        return s_disc;
    s = SDL_CreateRGBSurfaceWithFormat(0, size, size, 32, SDL_PIXELFORMAT_RGBA32);
    if (!s)
        return NULL;
    SDL_LockSurface(s);
    for (y = 0; y < size; y++) {
        Uint32 *row = (Uint32 *)((Uint8 *)s->pixels + y * s->pitch);
        for (x = 0; x < size; x++) {
            float dx = (x + 0.5f) - size * 0.5f, dy = (y + 0.5f) - size * 0.5f;
            float d = sqrtf(dx * dx + dy * dy);
            float edge = size * 0.5f - 0.5f;
            float a = (d <= edge) ? 1.0f : (edge + 1.0f - d);
            if (a < 0.0f) a = 0.0f;
            if (a > 1.0f) a = 1.0f;
            row[x] = SDL_MapRGBA(s->format, 255, 255, 255, (Uint8)(a * 255.0f));
        }
    }
    SDL_UnlockSurface(s);
    t = SDL_CreateTextureFromSurface(ren, s);
    SDL_FreeSurface(s);
    if (t)
        SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
    s_disc = t;
    return s_disc;
}

static void fill_circle(SDL_Renderer *ren, SDL_Texture *disc, float cx, float cy,
                        float r, SDL_Color col)
{
    SDL_FRect dst = { cx - r, cy - r, r * 2.0f, r * 2.0f };

    SDL_SetTextureColorMod(disc, col.r, col.g, col.b);
    SDL_SetTextureAlphaMod(disc, col.a);
    SDL_RenderCopyF(ren, disc, NULL, &dst);
}

/* AddCircle(..., 48): a 48-segment outline, 2.5% of the radius thick. */
static void ring_circle(SDL_Renderer *ren, float cx, float cy, float r, SDL_Color col)
{
    int i;
    float prev_x = 0.0f, prev_y = 0.0f;
    float thickness = r * 0.025f < 1.0f ? 1.0f : r * 0.025f;

    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(ren, col.r, col.g, col.b, col.a);
    for (i = 0; i <= SEGMENTS; i++) {
        float a = (float)i * 6.2831853f / (float)SEGMENTS;
        float x = cx + r * cosf(a), y = cy + r * sinf(a);
        if (i) {
            float dx = x - prev_x, dy = y - prev_y;
            float len = sqrtf(dx * dx + dy * dy);
            if (len > 0.0f) {
                float nx = -dy / len * thickness * 0.5f;
                float ny = dx / len * thickness * 0.5f;
                SDL_RenderDrawLineF(ren, prev_x + nx, prev_y + ny, x + nx, y + ny);
                SDL_RenderDrawLineF(ren, prev_x - nx, prev_y - ny, x - nx, y - ny);
            }
        }
        prev_x = x;
        prev_y = y;
    }
}

static void fill_tri(SDL_Renderer *ren, float ax, float ay, float bx, float by,
                     float cx, float cy, SDL_Color col)
{
    SDL_Vertex v[3];

    memset(v, 0, sizeof v);
    v[0].position.x = ax; v[0].position.y = ay;
    v[1].position.x = bx; v[1].position.y = by;
    v[2].position.x = cx; v[2].position.y = cy;
    v[0].color = v[1].color = v[2].color = col;
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    SDL_RenderGeometry(ren, NULL, v, 3, NULL, 0);
}

/* 5x7 glyphs: just the characters the labels use. */
static const unsigned char *glyph(char ch)
{
    static const unsigned char A[7] = { 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 };
    static const unsigned char B[7] = { 0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E };
    static const unsigned char C[7] = { 0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E };
    static const unsigned char D[7] = { 0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E };
    static const unsigned char E[7] = { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F };
    static const unsigned char K[7] = { 0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11 };
    static const unsigned char L[7] = { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F };
    static const unsigned char P[7] = { 0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10 };
    static const unsigned char R[7] = { 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11 };
    static const unsigned char S[7] = { 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E };
    static const unsigned char T[7] = { 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 };
    static const unsigned char X[7] = { 0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11 };
    static const unsigned char Y[7] = { 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04 };
    static const unsigned char H[7] = { 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 };
    static const unsigned char I[7] = { 0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E };
    static const unsigned char N[7] = { 0x11, 0x19, 0x19, 0x15, 0x13, 0x13, 0x11 };
    static const unsigned char W[7] = { 0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11 };
    static const unsigned char N3[7] = { 0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E };

    switch (ch) {
        case 'A': return A;
        case 'B': return B;
        case 'C': return C;
        case 'D': return D;
        case 'E': return E;
        case 'H': return H;
        case 'I': return I;
        case 'K': return K;
        case 'L': return L;
        case 'N': return N;
        case 'P': return P;
        case 'R': return R;
        case 'S': return S;
        case 'T': return T;
        case 'W': return W;
        case 'X': return X;
        case 'Y': return Y;
        case '3': return N3;
        default:  return NULL;
    }
}

/* One letter fills most of the circle; longer labels are fitted to its width.
 * The original picks a font size (0.95r, or at most 0.62r with a width fit);
 * our glyphs have a cap height of 7 units, so 0.72 of that size is the
 * comparable scale. */
static float label_scale(const char *text, float r)
{
    size_t len = strlen(text);
    float size, scale;

    if (len == 1) {
        size = r * 0.95f;
    } else {
        float fit = r * 1.35f / ((float)len * 0.58f);
        size = r * 0.62f < fit ? r * 0.62f : fit;
    }
    scale = size * 0.72f / 7.0f;
    if (len > 1 && 6.0f * (float)len * scale > 1.45f * r)
        scale = 1.45f * r / (6.0f * (float)len);
    return scale;
}

static void draw_label(SDL_Renderer *ren, const char *text, float cx, float cy,
                       float r, SDL_Color col)
{
    float scale = label_scale(text, r);
    float w, x0, y0;
    size_t i;
    int row, col_i;

    if (scale <= 0.0f)
        return;
    w = (6.0f * (float)strlen(text) - 1.0f) * scale;
    x0 = cx - w * 0.5f;
    y0 = cy - 3.5f * scale;
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(ren, col.r, col.g, col.b, col.a);
    for (i = 0; text[i]; i++) {
        const unsigned char *g = glyph(text[i]);
        if (!g)
            continue;
        for (row = 0; row < 7; row++) {
            for (col_i = 0; col_i < 5; col_i++) {
                if (g[row] & (0x10u >> col_i)) {
                    SDL_FRect px = { x0 + ((float)i * 6.0f + (float)col_i) * scale,
                                     y0 + (float)row * scale,
                                     scale + 0.4f, scale + 0.4f };
                    SDL_RenderFillRectF(ren, &px);
                }
            }
        }
    }
}

static void draw_control(SDL_Renderer *ren, SDL_Texture *disc, const control *c, int held)
{
    SDL_Color fill = held ? (SDL_Color){ HELD_R, HELD_G, HELD_B, HELD_A }
                          : (SDL_Color){ FILL_R, FILL_G, FILL_B, FILL_A };
    SDL_Color ring = { RING_R, RING_G, RING_B, RING_A };
    SDL_Color label = c->label_color;

    if (c->r <= 0.0f)
        return;

    if (c->kind == KIND_STICK) {
        float cx = held ? s_stick_ox[c->index] : c->x;
        float cy = held ? s_stick_oy[c->index] : c->y;
        float kx, ky;

        /* Neither stick is drawn at rest: any touch on empty screen space works
         * the stick of that half, so a parked ring only reads as a control that
         * has to be hit. */
        if (!held)
            return;
        fill_circle(ren, disc, cx, cy, c->r, fill);
        ring_circle(ren, cx, cy, c->r, ring);
        kx = cx + s_stick_x[c->index] * c->r * 0.55f;
        ky = cy + s_stick_y[c->index] * c->r * 0.55f;
        fill_circle(ren, disc, kx, ky, c->r * 0.34f,
                    (SDL_Color){ KNOB_R, KNOB_G, KNOB_B, KNOB_A });
        return;
    }

    fill_circle(ren, disc, c->x, c->y, c->r, fill);
    ring_circle(ren, c->x, c->y, c->r, ring);

    if (c->kind == KIND_ARROW) {
        float t = c->r * 0.42f;
        float ax, ay, bx, by, cx2, cy2;

        switch (c->index) {
            case 0: ax = c->x; ay = c->y - t; bx = c->x - t; by = c->y + t * 0.6f;
                    cx2 = c->x + t; cy2 = c->y + t * 0.6f; break;
            case 1: ax = c->x; ay = c->y + t; bx = c->x + t; by = c->y - t * 0.6f;
                    cx2 = c->x - t; cy2 = c->y - t * 0.6f; break;
            case 2: ax = c->x - t; ay = c->y; bx = c->x + t * 0.6f; by = c->y + t;
                    cx2 = c->x + t * 0.6f; cy2 = c->y - t; break;
            default: ax = c->x + t; ay = c->y; bx = c->x - t * 0.6f; by = c->y - t;
                    cx2 = c->x - t * 0.6f; cy2 = c->y + t; break;
        }
        fill_tri(ren, ax, ay, bx, by, cx2, cy2, kLabel);
        return;
    }

    if (c->label && c->label[0])
        draw_label(ren, c->label, c->x, c->y, c->r, label);
}

/* ---- pad state -------------------------------------------------------- */

static int pad_attached(void)
{
    int n, i;

    /* Android SDL2 also reports the accelerometer as a joystick, and it is not
     * a controller: a controller has buttons, an accelerometer has none, so
     * that is the test -- it also catches a pad SDL has no mapping for, which
     * SDL_IsGameController alone would miss. */
    n = SDL_NumJoysticks();
    for (i = 0; i < n; i++) {
        SDL_Joystick *j;
        int buttons;

        if (SDL_IsGameController(i))
            return 1;
        j = SDL_JoystickOpen(i);
        if (!j)
            continue;
        buttons = SDL_JoystickNumButtons(j);
        SDL_JoystickClose(j);
        if (buttons >= 4)
            return 1;
    }
    return 0;
}

/* The overlay is for touch. In AUTO it hides while the last input came from
 * anything else -- a controller, a handheld's built-in buttons (they arrive as
 * keys), a Bluetooth mouse -- and comes back on the next touch. Being attached
 * is not enough: a pad plugged in once used to remove the overlay for the rest
 * of the session, and a handheld that reports its buttons as a keyboard never
 * removed it at all. ON ignores all of that, OFF is OFF. */
static int pad_present(void)
{
    if (s_mode == TOUCH_PAD_AUTO && getenv("RECOMP_TOUCH_FORCE_HIDE"))
        return 1;   /* diagnostic: prove the hide path without unplugging a pad */
    return touch_pad_hidden(s_mode, pad_attached(), s_touched_ms, s_pad_used_ms);
}

static void set_button(int button, int on)
{
    static const struct { int button; uint8_t bit; int analog; } map[] = {
        { BTN_UP,    0x01, -1 }, { BTN_DOWN,  0x02, -1 },
        { BTN_LEFT,  0x04, -1 }, { BTN_RIGHT, 0x08, -1 },
        { BTN_START, 0x10, -1 }, { BTN_BACK,  0x20, -1 },
        { BTN_A,     0x00,  0 }, { BTN_B,     0x00,  1 },
        { BTN_X,     0x00,  2 }, { BTN_Y,     0x00,  3 },
        /* Analog channels, in the pad's own order: A B X Y Black White L R. */
        { BTN_LT,    0x00,  6 }, { BTN_RT,    0x00,  7 },
    };
    size_t i;

    /* Black and White are the same handstand in SSX 3, so one button sets both
     * and whichever the guest looks at is satisfied. */
    if (button == BTN_HAND) {
        s_analog[4] = s_analog[5] = (uint8_t)(on ? 255 : 0);
        return;
    }
    for (i = 0; i < sizeof map / sizeof map[0]; i++) {
        if (map[i].button != button)
            continue;
        if (map[i].bit)
            s_digital = (uint8_t)(on ? (s_digital | map[i].bit)
                                     : (s_digital & ~map[i].bit));
        else
            s_analog[map[i].analog] = (uint8_t)(on ? 255 : 0);
        return;
    }
}

static void release_all(void)
{
    s_digital = 0;
    memset(s_analog, 0, sizeof s_analog);
    memset(s_held, 0, sizeof s_held);
    s_nfingers = 0;
    s_stick_x[0] = s_stick_x[1] = s_stick_y[0] = s_stick_y[1] = 0.0f;
    s_stick_owned[0] = s_stick_owned[1] = 0;
    s_buttons_logged = 0;
}

static void touch_report(uint8_t *out)
{
    int i;

    if (!s_enabled || s_pad_present)
        return;
    out[2] |= s_digital;
    for (i = 0; i < 8; i++)
        if (s_analog[i] > out[4 + i])
            out[4 + i] = s_analog[i];

    for (i = 0; i < 2; i++) {
        float x = s_stick_x[i], y = s_stick_y[i];
        float len = sqrtf(x * x + y * y);
        int16_t vx = 0, vy = 0;

        /* Radial dead zone, then rescale so the zone's edge is zero and the rim
         * is full: the original's mapping, with screen Y inverted. */
        if (len >= kDeadZone && len > 0.0f) {
            float t = (len - kDeadZone) / (1.0f - kDeadZone);
            float scale;
            if (t > 1.0f) t = 1.0f;
            scale = t / len;
            x *= scale;
            y *= scale;
            if (x > 1.0f) x = 1.0f;
            if (x < -1.0f) x = -1.0f;
            if (y > 1.0f) y = 1.0f;
            if (y < -1.0f) y = -1.0f;
            vx = (int16_t)(x * 32767.0f);
            vy = (int16_t)(-y * 32767.0f);
        }
        if (getenv("RECOMP_TOUCH_TRACE")) {
            /* Only a change worth seeing: what the guest is actually fed when
             * someone presses a button should stay 0,0. */
            static int16_t last_x[2], last_y[2];
            long dx = (long)vx - last_x[i], dy = (long)vy - last_y[i];
            if (dx > 300 || dx < -300 || dy > 300 || dy < -300) {
                TLOG("stick %d -> %d,%d", i, (int)vx, (int)vy);
                last_x[i] = vx;
                last_y[i] = vy;
            }
        }
        if (!vx && !vy)
            continue;
        memcpy(&out[12 + i * 4], &vx, sizeof vx);
        memcpy(&out[14 + i * 4], &vy, sizeof vy);
    }
}

/* ---- touch handling --------------------------------------------------- */

/* ---- the D-pad -------------------------------------------------------- */

static void apply_buttons(const control *c);

static const int   kArrowOrder[4] = { BTN_UP, BTN_DOWN, BTN_LEFT, BTN_RIGHT };
static const char *const kArrowName[4] = { "up", "down", "left", "right" };

static int arrow_index(const control *c, int button)
{
    int i;

    for (i = 0; i < CONTROL_COUNT; i++)
        if (c[i].kind == KIND_ARROW && c[i].button == button)
            return i;
    return -1;
}

static int arrow_dir_of(int button)
{
    int i;

    for (i = 0; i < 4; i++)
        if (kArrowOrder[i] == button)
            return i;
    return -1;
}

static void dpad_start(const control *c, touch_finger *f, float px, float py)
{
    float cx = 0.0f, cy = 0.0f, sw = TOUCH_DP_SWITCH * (float)s_win_h;
    int i, n = 0;

    for (i = 0; i < CONTROL_COUNT; i++)
        if (c[i].kind == KIND_ARROW) {
            cx += c[i].x;
            cy += c[i].y;
            n++;
        }
    if (!n)
        return;
    cx /= (float)n;
    cy /= (float)n;

    /* Where it landed on the pad is the first direction, corners included. */
    touch_dpad_land(f, touch_dpad_land_bits(px, py, cx, cy, sw), px, py);
}

static void dpad_motion(const control *c, touch_finger *f, float px, float py)
{
    if (touch_dpad_slide(f, px, py, TOUCH_DP_SWITCH * (float)s_win_h))
        apply_buttons(c);
}

/* The button under a finger, or the stick of that half of the screen. */
static unsigned buttons_at(const control *c, float px, float py);
static int nearest_button(const control *c, unsigned mask, float px, float py);

static int hit_test(const control *c, float px, float py, float w)
{
    int best = -1, i;
    float best_distance = 1e30f;
    unsigned under = buttons_at(c, px, py);

    /* A thumb inside a button's capture ring means that button, even where the
     * point would otherwise fall through to a stick's resting place. */
    if (under)
        return nearest_button(c, under, px, py);

    /* The whole pad is a hit, out to the rim of an arrow and a little past it,
     * so a thumb sliding across it never falls through to the stick. */
    {
        float cx = 0.0f, cy = 0.0f, arm = 0.0f, spread;
        int n = 0, near = -1;
        float nearest = 1e30f;

        for (i = 0; i < CONTROL_COUNT; i++)
            if (c[i].kind == KIND_ARROW) {
                cx += c[i].x;
                cy += c[i].y;
                n++;
            }
        if (n) {
            cx /= (float)n;
            cy /= (float)n;
            for (i = 0; i < CONTROL_COUNT; i++) {
                float dx, dy, d;
                if (c[i].kind != KIND_ARROW)
                    continue;
                dx = c[i].x - cx;
                dy = c[i].y - cy;
                d = sqrtf(dx * dx + dy * dy);
                if (d > arm)
                    arm = d;
            }
            spread = arm * 1.5f;
            if (fabsf(px - cx) <= spread && fabsf(py - cy) <= spread) {
                for (i = 0; i < CONTROL_COUNT; i++) {
                    float dx, dy, d;
                    if (c[i].kind != KIND_ARROW)
                        continue;
                    dx = px - c[i].x;
                    dy = py - c[i].y;
                    d = sqrtf(dx * dx + dy * dy);
                    if (d < nearest) {
                        nearest = d;
                        near = i;
                    }
                }
                if (near >= 0)
                    return near;
            }
        }
    }

    for (i = 0; i < (int)s_nctrl; i++) {
        float capture, distance;
        if (c[i].r <= 0.0f || c[i].kind == KIND_STICK)
            continue;
        capture = c[i].r * 1.25f;
        distance = sqrtf((px - c[i].x) * (px - c[i].x) + (py - c[i].y) * (py - c[i].y));
        if (distance <= capture && distance / capture < best_distance) {
            best_distance = distance / capture;
            best = i;
        }
    }
    if (best >= 0)
        return best;
    return px < w * 0.5f ? 0 : 1;   /* controls 0 and 1 are the sticks */
}

/* The diamond works the way the D-pad does: each axis fires on its own once the
 * finger is off the centre that way, so a thumb planted between Y and B is
 * both. Four separate circles only ever overlapped in a narrow lens between
 * neighbours and not at all across the diamond. */
#define FACE_SWITCH  0.45f
#define FACE_REACH   1.42f


static unsigned face_zone(const control *c, float px, float py)
{
    float dx = px - s_face_cx, dy = py - s_face_cy;
    float t = FACE_SWITCH * s_face_r, lim = FACE_REACH * s_face_r;
    unsigned mask = 0;
    int i;

    if (s_face_r <= 0.0f || dx * dx + dy * dy > lim * lim)
        return 0;

    for (i = 0; i < (int)s_nctrl; i++) {
        int on;

        switch (c[i].button) {
        case BTN_Y: on = dy <= -t; break;
        case BTN_A: on = dy >= t; break;
        case BTN_X: on = dx <= -t; break;
        case BTN_B: on = dx >= t; break;
        default: continue;
        }
        if (on)
            mask |= 1u << i;
    }
    if (!mask) {
        /* Dead centre still means a button: whichever way the thumb leans. */
        int want = fabsf(dx) > fabsf(dy) ? (dx < 0.0f ? BTN_X : BTN_B)
                                         : (dy < 0.0f ? BTN_Y : BTN_A);

        for (i = 0; i < (int)s_nctrl; i++)
            if (c[i].button == want) {
                mask = 1u << i;
                break;
            }
    }
    return mask;
}

/* Buttons under a point: the diamond by its axes, everything else by a capture
 * ring wider than the drawn circle. */
static unsigned buttons_at(const control *c, float px, float py)
{
    unsigned mask = face_zone(c, px, py);
    int i;

    for (i = 0; i < (int)s_nctrl; i++) {
        float r, dx, dy;

        if (c[i].kind != KIND_BUTTON && c[i].kind != KIND_TRIGGER)
            continue;
        if (c[i].button == BTN_A || c[i].button == BTN_B ||
            c[i].button == BTN_X || c[i].button == BTN_Y)
            continue;           /* the diamond is a zone, not four circles */
        r = c[i].r * 1.55f;
        dx = px - c[i].x;
        dy = py - c[i].y;
        if (dx * dx + dy * dy <= r * r)
            mask |= 1u << i;
    }
    return mask;
}

static int nearest_button(const control *c, unsigned mask, float px, float py)
{
    int i, best = -1;
    float best_d = 1e30f;

    for (i = 0; i < (int)s_nctrl; i++) {
        float dx, dy, d;

        if (!(mask & (1u << i)))
            continue;
        dx = px - c[i].x;
        dy = py - c[i].y;
        d = dx * dx + dy * dy;
        if (d < best_d) {
            best_d = d;
            best = i;
        }
    }
    return best >= 0 ? best : 0;
}

/* The pad state is the union of every finger's set, so two fingers may hold the
 * same button and one of them lifting does not release it. A D-pad finger's
 * directions ride in the same union (touch_pad_dpad.h), so no other control's
 * press, move or release can clear a held direction. */
static void apply_buttons(const control *c)
{
    int arrow_ctrl[4];
    unsigned all;
    int i;

    for (i = 0; i < 4; i++)
        arrow_ctrl[i] = arrow_index(c, kArrowOrder[i]);
    all = touch_fingers_union(s_fingers, s_nfingers, arrow_ctrl);
    if (all != s_buttons_logged) {
        s_buttons_logged = all;
        TLOG("buttons %04x", all);
    }
    for (i = 0; i < (int)s_nctrl; i++) {
        int want = (int)((all >> i) & 1u);
        int dir;

        if (s_held[i] == want)
            continue;
        s_held[i] = want;
        if (c[i].button != BTN_NONE)
            set_button(c[i].button, want);
        if (c[i].kind == KIND_ARROW && getenv("RECOMP_TOUCH_TRACE") &&
            (dir = arrow_dir_of(c[i].button)) >= 0)
            TLOG("dpad %s %s", kArrowName[dir], want ? "on" : "off");
    }
}

static int finger_slot(SDL_FingerID id)
{
    int i;

    for (i = 0; i < s_nfingers; i++)
        if (s_fingers[i].id == id)
            return i;
    return -1;
}

static void track_controllers(void)
{
    /* A controller plugged or unplugged mid-game: the overlay follows. */
    int present = pad_present();

    if (present == s_pad_present)
        return;
    s_pad_present = present;
    if (present)
        release_all();
    TLOG("controller %s: on-screen pad %s", present ? "connected" : "removed",
         present ? "hidden" : "shown");
}

/* ---- public ----------------------------------------------------------- */

/* Install the pad once: the joystick subsystem it reads controllers from, the
 * hook into the pad report, and the trace that says what was found. Reached
 * from touch_pad_init, and again if a live mode change turns the pad back on. */
static void touch_pad_start(void)
{
    if (s_enabled)
        return;
    /* The accelerometer must not count as a controller: on a phone that has one
     * it would hide the pad forever. */
    SDL_SetHint(SDL_HINT_ACCELEROMETER_AS_JOYSTICK, "0");
    if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0)
        TLOG("SDL joystick init failed: %s", SDL_GetError());
    s_enabled = 1;
    s_pad_present = pad_present();
    xbox_pad_override = touch_report;
    touch_script_start();
    {
        int n = SDL_NumJoysticks(), i;

        for (i = 0; i < n; i++) {
            SDL_Joystick *j = SDL_JoystickOpen(i);
            int buttons = j ? SDL_JoystickNumButtons(j) : -1;

            TLOG("joystick %d: \"%s\", %d buttons, game controller: %d", i,
                 SDL_JoystickNameForIndex(i), buttons, SDL_IsGameController(i));
            if (j)
                SDL_JoystickClose(j);
        }
        TLOG("on-screen controls ready (%s: %d joystick(s), controller %s, pad %s)",
             kModeName[s_mode], n, pad_attached() ? "attached" : "absent",
             s_pad_present ? "hidden" : "shown");
    }
}

void touch_pad_init(void)
{
    s_mode = touch_pad_mode_of(getenv("RECOMP_TOUCH_PAD"));
    if (s_mode == TOUCH_PAD_OFF) {
        TLOG("on-screen controls off");
        return;
    }
    touch_pad_start();
}

void touch_pad_set_mode(int mode)
{
    if (mode < TOUCH_PAD_OFF || mode > TOUCH_PAD_AUTO)
        mode = TOUCH_PAD_AUTO;
    if (mode == s_mode)
        return;
    s_mode = mode;
    if (mode != TOUCH_PAD_OFF)
        touch_pad_start();
    /* A mode change is a visibility change, and the row that made it is on
     * screen: settle it here rather than at the next input event. */
    {
        int present = pad_present();

        if (present != s_pad_present) {
            s_pad_present = present;
            if (present)
                release_all();
        }
    }
    TLOG("on-screen controls %s: pad %s", kModeName[s_mode],
         (s_enabled && !s_pad_present) ? "shown" : "hidden");
}

int touch_pad_mode(void)
{
    return s_mode;
}

int touch_pad_buttons(unsigned short *buttons, unsigned char *analog)
{
    static const unsigned short face[4] = { 0x1000, 0x2000, 0x4000, 0x8000 };
    int i;

    if (!s_enabled || s_pad_present || !buttons)
        return 0;
    *buttons |= s_digital;
    for (i = 0; i < 4; i++)
        if (s_analog[i] >= 128)
            *buttons |= face[i];
    if (analog)
        for (i = 0; i < 8; i++)
            if (s_analog[i] > analog[i])
                analog[i] = s_analog[i];
    return 1;
}

int touch_pad_enabled(void)
{
    return s_enabled && !s_pad_present;
}

void touch_pad_event(const SDL_Event *e, SDL_Renderer *ren)
{
    control ctrl[CONTROL_COUNT];
    float px, py;
    int index, dirty = 0;

    if (!s_enabled)
        return;
    if (!ren && (s_win_w <= 0 || s_win_h <= 0))
        return;
    if ((s_win_w <= 0 || s_win_h <= 0) && ren) {
        SDL_GetRendererOutputSize(ren, &s_win_w, &s_win_h);
        if (s_win_w <= 0 || s_win_h <= 0)
            return;
    }

    if (e->type == SDL_JOYDEVICEADDED || e->type == SDL_JOYDEVICEREMOVED) {
        track_controllers();
        return;
    }

    /* Which input the player last used: touch keeps the overlay, everything
     * else removes it. A stick that is only resting jitters by a few counts and
     * is not use, so an axis has to move a quarter of its travel to count. */
    switch (e->type) {
    case SDL_FINGERDOWN:
    case SDL_FINGERMOTION:
        s_touched_ms = SDL_GetTicks();
        dirty = 1;
        break;
    case SDL_CONTROLLERAXISMOTION:
        if (e->caxis.value > -kUseAxis && e->caxis.value < kUseAxis)
            break;
        s_pad_used_ms = SDL_GetTicks();
        dirty = 1;
        break;
    case SDL_JOYAXISMOTION:
        if (e->jaxis.value > -kUseAxis && e->jaxis.value < kUseAxis)
            break;
        s_pad_used_ms = SDL_GetTicks();
        dirty = 1;
        break;
    case SDL_KEYDOWN:
    case SDL_CONTROLLERBUTTONDOWN:
    case SDL_JOYBUTTONDOWN:
    case SDL_JOYHATMOTION:
        s_pad_used_ms = SDL_GetTicks();
        dirty = 1;
        break;
    case SDL_MOUSEBUTTONDOWN:
        /* Android synthesises one of these per tap, so the finger above already
         * counted it; counting it again would take the pad away on the very
         * touch that brought it back. */
        if (e->button.which == SDL_TOUCH_MOUSEID)
            break;
        s_pad_used_ms = SDL_GetTicks();
        dirty = 1;
        break;
    default:
        break;
    }
    /* Only an input that moved the rule re-reads the controller: the presenter
     * hands over every event, and most of them (a finger dragged across the
     * glass, a window event) cannot change which input came last. */
    if (dirty)
        track_controllers();

    /* Touches only. SDL also synthesises a mouse event per tap, in a different
     * coordinate space (2/3 of the surface on this phone), which made a press
     * on START land in the left half and grab the stick. */
    if (e->type != SDL_FINGERDOWN && e->type != SDL_FINGERMOTION &&
        e->type != SDL_FINGERUP)
        return;

    build_layout(ctrl, (float)s_win_w, (float)s_win_h);

    switch (e->type) {
        case SDL_FINGERDOWN: {
            SDL_FingerID id = e->tfinger.fingerId;
            unsigned mask = 0;

            if (s_pad_present || s_nfingers >= MAX_FINGERS || finger_slot(id) >= 0)
                return;
            px = e->tfinger.x * (float)s_win_w;
            py = e->tfinger.y * (float)s_win_h;
            index = hit_test(ctrl, px, py, (float)s_win_w);
            if (index < 0 || index >= CONTROL_COUNT)
                return;

            if (ctrl[index].kind == KIND_ARROW) {
                /* Each finger on the D-pad keeps its own direction bits: a
                 * second finger may hold another direction at the same time. */
            } else if (ctrl[index].kind == KIND_STICK) {
                /* A stick centres under the finger, kept fully on screen; one
                 * finger per stick. */
                int stick = ctrl[index].index;
                if (s_stick_owned[stick])
                    return;
                s_stick_owned[stick] = 1;
                s_stick_ox[stick] = px < ctrl[index].r ? ctrl[index].r
                                    : (px > (float)s_win_w - ctrl[index].r
                                           ? (float)s_win_w - ctrl[index].r : px);
                s_stick_oy[stick] = py < ctrl[index].r ? ctrl[index].r
                                    : (py > (float)s_win_h - ctrl[index].r
                                           ? (float)s_win_h - ctrl[index].r : py);
                s_stick_x[stick] = s_stick_y[stick] = 0.0f;
            } else {
                /* Every button under the thumb, not only the nearest. A landing
                 * on the rim between two still takes the closest one. */
                mask = buttons_at(ctrl, px, py);
                if (!mask)
                    mask = 1u << index;
            }
            s_fingers[s_nfingers] = (touch_finger){ (uint64_t)id, index, mask,
                                                    0, 0.0f, 0.0f };
            s_nfingers++;

            if (ctrl[index].kind == KIND_ARROW) {
                dpad_start(ctrl, &s_fingers[s_nfingers - 1], px, py);
                apply_buttons(ctrl);
            } else if (ctrl[index].kind != KIND_STICK) {
                apply_buttons(ctrl);
            }

            if (getenv("RECOMP_TOUCH_TRACE"))
                TLOG("down id=%lld %.0f,%.0f -> %d %s", (long long)id, (double)px,
                     (double)py, index, ctrl[index].label);
            return;
        }
        case SDL_FINGERMOTION: {
            SDL_FingerID id = e->tfinger.fingerId;
            int slot = finger_slot(id);
            int stick;

            if (slot < 0)
                return;
            px = e->tfinger.x * (float)s_win_w;
            py = e->tfinger.y * (float)s_win_h;
            index = s_fingers[slot].ctrl;
            if (ctrl[index].kind == KIND_ARROW) {
                dpad_motion(ctrl, &s_fingers[slot], px, py);
                return;
            }
            if (ctrl[index].kind != KIND_STICK) {
                s_fingers[slot].buttons = buttons_at(ctrl, px, py);
                apply_buttons(ctrl);
                return;
            }
            stick = ctrl[index].index;
            {
                float x = (px - s_stick_ox[stick]) / (ctrl[index].r * 0.85f);
                float y = (py - s_stick_oy[stick]) / (ctrl[index].r * 0.85f);
                float len = sqrtf(x * x + y * y);
                if (len > 1.0f) {
                    x /= len;
                    y /= len;
                }
                s_stick_x[stick] = x;
                s_stick_y[stick] = y;
            }
            return;
        }
        case SDL_FINGERUP: {
            SDL_FingerID id = e->tfinger.fingerId;
            int slot = finger_slot(id);

            if (slot < 0)
                return;
            index = s_fingers[slot].ctrl;
            s_fingers[slot] = s_fingers[--s_nfingers];
            if (getenv("RECOMP_TOUCH_TRACE"))
                TLOG("up id=%lld -> %d %s", (long long)id, index, ctrl[index].label);
            if (ctrl[index].kind == KIND_STICK) {
                int stick = ctrl[index].index;
                s_stick_owned[stick] = 0;
                s_stick_x[stick] = s_stick_y[stick] = 0.0f;
            } else {
                apply_buttons(ctrl);
            }
            return;
        }
        default:
            return;
    }
}

/* ---- Vulkan overlay geometry --------------------------------------------
 * The same layout and look as draw_control, emitted as triangle lists for the
 * swapchain present path (no SDL_Renderer there). Vertex = XbVkOvlVert
 * (vk_present.h): x, y, u, v, r, g, b, a. */

typedef struct { float x, y, u, v, r, g, b, a; } OvlV;

static OvlV *s_ov_tex, *s_ov_sol;
static int s_n_tex, s_c_tex, s_n_sol, s_c_sol;

static OvlV *ovl_room(OvlV **v, int *n, int *cap, int count)
{
    OvlV *p;
    if (*cap - *n < count) {
        int nc = *cap ? *cap * 2 : 512;
        while (nc - *n < count)
            nc *= 2;
        p = (OvlV *)realloc(*v, (size_t)nc * sizeof **v);
        if (!p)
            return NULL;
        *v = p; *cap = nc;
    }
    p = *v + *n;
    *n += count;
    return p;
}

static void ovl_set(OvlV *p, float x, float y, float u, float v, SDL_Color c)
{
    p->x = x; p->y = y; p->u = u; p->v = v;
    p->r = c.r / 255.0f; p->g = c.g / 255.0f; p->b = c.b / 255.0f; p->a = c.a / 255.0f;
}

static void ovl_disc(float cx, float cy, float r, SDL_Color col)
{
    float x0 = cx - r, y0 = cy - r, x1 = cx + r, y1 = cy + r;
    OvlV *p = ovl_room(&s_ov_tex, &s_n_tex, &s_c_tex, 6);
    if (!p) return;
    ovl_set(&p[0], x0, y0, 0, 0, col); ovl_set(&p[1], x1, y0, 1, 0, col);
    ovl_set(&p[2], x1, y1, 1, 1, col);
    ovl_set(&p[3], x0, y0, 0, 0, col); ovl_set(&p[4], x1, y1, 1, 1, col);
    ovl_set(&p[5], x0, y1, 0, 1, col);
}

static void ovl_line(float x0, float y0, float x1, float y1, SDL_Color col)
{
    float dx = x1 - x0, dy = y1 - y0, len = sqrtf(dx * dx + dy * dy), nx, ny;
    OvlV *p;
    if (len < 0.0001f)
        return;
    nx = -dy / len * 0.5f; ny = dx / len * 0.5f;
    p = ovl_room(&s_ov_sol, &s_n_sol, &s_c_sol, 6);
    if (!p) return;
    ovl_set(&p[0], x0 + nx, y0 + ny, 0, 0, col); ovl_set(&p[1], x1 + nx, y1 + ny, 0, 0, col);
    ovl_set(&p[2], x1 - nx, y1 - ny, 0, 0, col);
    ovl_set(&p[3], x0 + nx, y0 + ny, 0, 0, col); ovl_set(&p[4], x1 - nx, y1 - ny, 0, 0, col);
    ovl_set(&p[5], x0 - nx, y0 - ny, 0, 0, col);
}

static void ovl_ring(float cx, float cy, float r, SDL_Color col)
{
    int i;
    float thickness = r * 0.025f < 1.0f ? 1.0f : r * 0.025f;
    float prev_x = 0.0f, prev_y = 0.0f;
    for (i = 0; i <= SEGMENTS; i++) {
        float a = (float)i * 6.2831853f / (float)SEGMENTS;
        float x = cx + r * cosf(a), y = cy + r * sinf(a);
        if (i) {
            float dx = x - prev_x, dy = y - prev_y, len = sqrtf(dx * dx + dy * dy);
            if (len > 0.0f) {
                float nx = -dy / len * thickness * 0.5f, ny = dx / len * thickness * 0.5f;
                ovl_line(prev_x + nx, prev_y + ny, x + nx, y + ny, col);
                ovl_line(prev_x - nx, prev_y - ny, x - nx, y - ny, col);
            }
        }
        prev_x = x; prev_y = y;
    }
}

static void ovl_tri(float ax, float ay, float bx, float by, float cx, float cy, SDL_Color col)
{
    OvlV *p = ovl_room(&s_ov_sol, &s_n_sol, &s_c_sol, 3);
    if (!p) return;
    ovl_set(&p[0], ax, ay, 0, 0, col);
    ovl_set(&p[1], bx, by, 0, 0, col);
    ovl_set(&p[2], cx, cy, 0, 0, col);
}

static void ovl_label(const char *text, float cx, float cy, float r, SDL_Color col)
{
    float scale = label_scale(text, r), w, x0, y0;
    size_t i;
    int row, col_i;
    if (scale <= 0.0f)
        return;
    w = (6.0f * (float)strlen(text) - 1.0f) * scale;
    x0 = cx - w * 0.5f;
    y0 = cy - 3.5f * scale;
    for (i = 0; text[i]; i++) {
        const unsigned char *g = glyph(text[i]);
        if (!g)
            continue;
        for (row = 0; row < 7; row++)
            for (col_i = 0; col_i < 5; col_i++)
                if (g[row] & (0x10u >> col_i)) {
                    float px = x0 + ((float)i * 6.0f + (float)col_i) * scale;
                    float py = y0 + (float)row * scale, sz = scale + 0.4f;
                    OvlV *q = ovl_room(&s_ov_sol, &s_n_sol, &s_c_sol, 6);
                    if (!q)
                        return;
                    ovl_set(&q[0], px, py, 0, 0, col); ovl_set(&q[1], px + sz, py, 0, 0, col);
                    ovl_set(&q[2], px + sz, py + sz, 0, 0, col);
                    ovl_set(&q[3], px, py, 0, 0, col); ovl_set(&q[4], px + sz, py + sz, 0, 0, col);
                    ovl_set(&q[5], px, py + sz, 0, 0, col);
                }
    }
}

static void ovl_control(const control *c, int held)
{
    SDL_Color fill = held ? (SDL_Color){ HELD_R, HELD_G, HELD_B, HELD_A }
                          : (SDL_Color){ FILL_R, FILL_G, FILL_B, FILL_A };
    SDL_Color ring = { RING_R, RING_G, RING_B, RING_A };

    if (c->r <= 0.0f)
        return;
    if (c->kind == KIND_STICK) {
        float cx = held ? s_stick_ox[c->index] : c->x;
        float cy = held ? s_stick_oy[c->index] : c->y;
        float kx, ky;
        if (!held)
            return;
        ovl_disc(cx, cy, c->r, fill);
        ovl_ring(cx, cy, c->r, ring);
        kx = cx + s_stick_x[c->index] * c->r * 0.55f;
        ky = cy + s_stick_y[c->index] * c->r * 0.55f;
        ovl_disc(kx, ky, c->r * 0.34f, (SDL_Color){ KNOB_R, KNOB_G, KNOB_B, KNOB_A });
        return;
    }
    ovl_disc(c->x, c->y, c->r, fill);
    ovl_ring(c->x, c->y, c->r, ring);
    if (c->kind == KIND_ARROW) {
        float t = c->r * 0.42f, ax, ay, bx, by, cx2, cy2;
        switch (c->index) {
            case 0: ax = c->x; ay = c->y - t; bx = c->x - t; by = c->y + t * 0.6f;
                    cx2 = c->x + t; cy2 = c->y + t * 0.6f; break;
            case 1: ax = c->x; ay = c->y + t; bx = c->x + t; by = c->y - t * 0.6f;
                    cx2 = c->x - t; cy2 = c->y - t * 0.6f; break;
            case 2: ax = c->x - t; ay = c->y; bx = c->x + t * 0.6f; by = c->y + t;
                    cx2 = c->x + t * 0.6f; cy2 = c->y - t; break;
            default: ax = c->x + t; ay = c->y; bx = c->x - t * 0.6f; by = c->y - t;
                     cx2 = c->x - t * 0.6f; cy2 = c->y + t; break;
        }
        ovl_tri(ax, ay, bx, by, cx2, cy2, kLabel);
        return;
    }
    if (c->label && c->label[0])
        ovl_label(c->label, c->x, c->y, c->r, c->label_color);
}

void touch_pad_set_window_size(int w, int h)
{
    s_win_w = w; s_win_h = h;
}

const uint32_t *touch_pad_disc_pixels(int *w, int *h)
{
    static uint32_t px[128 * 128];
    static int made;
    if (!made) {
        const int size = 128;
        int x, y;
        for (y = 0; y < size; y++)
            for (x = 0; x < size; x++) {
                float dx = (x + 0.5f) - size * 0.5f, dy = (y + 0.5f) - size * 0.5f;
                float d = sqrtf(dx * dx + dy * dy), edge = size * 0.5f - 0.5f;
                float a = (d <= edge) ? 1.0f : (edge + 1.0f - d);
                if (a < 0.0f) a = 0.0f;
                if (a > 1.0f) a = 1.0f;
                px[y * size + x] = ((uint32_t)(a * 255.0f) << 24) | 0x00FFFFFFu;
            }
        made = 1;
    }
    if (w) *w = 128;
    if (h) *h = 128;
    return px;
}

int touch_pad_collect(int win_w, int win_h, const void **tex, int *ntex,
                      const void **sol, int *nsol)
{
    control ctrl[CONTROL_COUNT];
    unsigned long sig;
    int i, rebuilt = 0;

    *tex = NULL; *ntex = 0; *sol = NULL; *nsol = 0;
    if (!s_enabled)
        return 0;
    track_controllers();
    if (s_pad_present)
        return 0;
    if (win_w <= 0 || win_h <= 0)
        return 0;
    /* The geometry depends on the window and the pad state only. The window
     * thread polls this every ~2 ms; rebuilding ~9300 vertices (and the disc
     * trig) each time cost 5% of the process on the S24 while nothing moved. */
    sig = (unsigned long)(win_w * 65537u + win_h);
    for (i = 0; i < CONTROL_COUNT; i++)
        sig = sig * 1099511628211ull + (unsigned long)s_held[i];
    for (i = 0; i < 2; i++) {
        union { float f; uint32_t u; } x;
        x.f = s_stick_x[i];  sig = sig * 1099511628211ull + x.u;
        x.f = s_stick_y[i];  sig = sig * 1099511628211ull + x.u;
        x.f = s_stick_ox[i]; sig = sig * 1099511628211ull + x.u;
        x.f = s_stick_oy[i]; sig = sig * 1099511628211ull + x.u;
    }
    if (!s_geom_valid || sig != s_geom_sig) {
        s_geom_valid = 0;
        s_n_tex = s_n_sol = 0;
        build_layout(ctrl, (float)win_w, (float)win_h);
        for (i = 0; i < (int)s_nctrl; i++)
            ovl_control(&ctrl[i], s_held[i]);
        s_geom_sig = sig;
        s_geom_valid = 1;
        rebuilt = 1;
    }
    s_win_w = win_w; s_win_h = win_h;
    *tex = s_ov_tex; *ntex = s_n_tex; *sol = s_ov_sol; *nsol = s_n_sol;
    /* bit 0: the pad is showing; bit 1: the geometry was rebuilt for this call */
    return ((s_n_tex + s_n_sol) > 0 ? 1 : 0) | (rebuilt ? 2 : 0);
}

void touch_pad_render(SDL_Renderer *ren)
{
    control ctrl[CONTROL_COUNT];
    SDL_Texture *disc;
    int saved_w = 0, saved_h = 0, i;

    if (!s_enabled || !ren)
        return;

    track_controllers();
    if (s_pad_present)
        return;

    SDL_GetRendererOutputSize(ren, &s_win_w, &s_win_h);
    if (s_win_w <= 0 || s_win_h <= 0)
        return;
    build_layout(ctrl, (float)s_win_w, (float)s_win_h);
    disc = disc_texture(ren);
    if (!disc)
        return;

    /* The frame was just copied through the logical transform; the pad lives in
     * window pixels, so drop that transform for these draws. */
    SDL_RenderGetLogicalSize(ren, &saved_w, &saved_h);
    SDL_RenderSetLogicalSize(ren, 0, 0);
    for (i = 0; i < (int)s_nctrl; i++)
        draw_control(ren, disc, &ctrl[i], s_held[i]);
    SDL_RenderSetLogicalSize(ren, saved_w, saved_h);
}

#endif /* __ANDROID__ */
