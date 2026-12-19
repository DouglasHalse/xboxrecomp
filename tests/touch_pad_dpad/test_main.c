/* Host test for the on-screen pad's per-finger D-pad state and the union that
 * feeds the pad report (src/video/touch_pad_dpad.h).
 *
 * Issue #47: holding a D-pad direction and then pressing A (hold X, press a
 * direction, release to jump) dropped the held direction, because the D-pad
 * finger kept no bits in the per-finger union and any other button's press,
 * move or release recomputed the union without it. The rows below replay that
 * gesture and the rest of the D-pad rules: sliding with one thumb (diagonals,
 * switch distance), two fingers on the pad, the same arrow from two fingers,
 * and release_all().
 */
#include <stdio.h>
#include <string.h>

#include "../../src/video/touch_pad_dpad.h"

#define NCTRL 15
enum {
    STICK_L, STICK_R, ARROW_UP, ARROW_DOWN, ARROW_LEFT, ARROW_RIGHT,
    BTN_LT, BTN_A, BTN_B, BTN_X, BTN_Y, BTN_HAND, BTN_RT, BTN_BACK, BTN_START
};

static const int kArrowCtrl[4] = { ARROW_UP, ARROW_DOWN, ARROW_LEFT, ARROW_RIGHT };

#define WIN_H 1080.0f
#define SW    (TOUCH_DP_SWITCH * WIN_H)
#define DP_CX 500.0f
#define DP_CY 800.0f

typedef struct {
    touch_finger f[10];
    int nf;
    int held[NCTRL];
    int presses[NCTRL];     /* set_button(x, 1) calls */
    int releases[NCTRL];    /* set_button(x, 0) calls */
} pad;

static int failures;

#define CHECK(cond, ...) do { \
    if (!(cond)) { \
        printf("FAIL line %d: ", __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
        failures++; \
    } \
} while (0)

/* Mirrors apply_buttons() in touch_pad.c. */
static void pad_apply(pad *p)
{
    unsigned all = touch_fingers_union(p->f, p->nf, kArrowCtrl);
    int i;

    for (i = 0; i < NCTRL; i++) {
        int want = (int)((all >> i) & 1u);
        if (p->held[i] == want)
            continue;
        p->held[i] = want;
        if (want) p->presses[i]++; else p->releases[i]++;
    }
}

static touch_finger *f_by_id(pad *p, uint64_t id)
{
    int i;

    for (i = 0; i < p->nf; i++)
        if (p->f[i].id == id)
            return &p->f[i];
    return NULL;
}

/* FINGERDOWN on the D-pad: its landing point and first direction. */
static void pad_down_dpad(pad *p, uint64_t id, float px, float py)
{
    touch_finger *f = &p->f[p->nf++];

    memset(f, 0, sizeof *f);
    f->id = id;
    f->ctrl = ARROW_UP;
    touch_dpad_land(f, touch_dpad_land_bits(px, py, DP_CX, DP_CY, SW), px, py);
    pad_apply(p);
}

/* FINGERDOWN on a plain button: its own control bit. */
static void pad_down_btn(pad *p, uint64_t id, int ctrl)
{
    touch_finger *f = &p->f[p->nf++];

    memset(f, 0, sizeof *f);
    f->id = id;
    f->ctrl = ctrl;
    f->buttons = 1u << ctrl;
    pad_apply(p);
}

static void pad_slide(pad *p, uint64_t id, float px, float py)
{
    touch_finger *f = f_by_id(p, id);

    if (f && touch_dpad_slide(f, px, py, SW))
        pad_apply(p);
}

/* FINGERMOTION across the face diamond: the finger's mask becomes the new
 * control. */
static void pad_move_btn(pad *p, uint64_t id, int ctrl)
{
    touch_finger *f = f_by_id(p, id);

    if (!f)
        return;
    f->buttons = 1u << ctrl;
    pad_apply(p);
}

static void pad_up(pad *p, uint64_t id)
{
    int i;

    for (i = 0; i < p->nf; i++)
        if (p->f[i].id == id) {
            p->f[i] = p->f[--p->nf];
            pad_apply(p);
            return;
        }
}

static void pad_release_all(pad *p)
{
    p->nf = 0;
    memset(p->held, 0, sizeof p->held);
}

int main(void)
{
    pad p;

    /* 1. Issue #47's gesture: hold D-pad up, press and release A, slide on
     * another button, press START -- up stays on until the D-pad finger lifts. */
    memset(&p, 0, sizeof p);
    pad_down_dpad(&p, 0, DP_CX, DP_CY - 60.0f);
    CHECK(p.held[ARROW_UP] && !p.held[ARROW_DOWN] && !p.held[ARROW_LEFT] &&
          !p.held[ARROW_RIGHT], "landing on up: held up=%d down=%d left=%d right=%d",
          p.held[ARROW_UP], p.held[ARROW_DOWN], p.held[ARROW_LEFT], p.held[ARROW_RIGHT]);

    pad_down_btn(&p, 1, BTN_A);
    CHECK(p.held[ARROW_UP], "A down cleared the held up");
    CHECK(p.held[BTN_A], "A down did not press A");
    CHECK(p.releases[ARROW_UP] == 0, "A down emitted up off");

    pad_move_btn(&p, 1, BTN_B);         /* thumb slides across the diamond */
    CHECK(p.held[ARROW_UP], "button motion cleared the held up");
    CHECK(!p.held[BTN_A] && p.held[BTN_B], "button motion did not move A to B");

    pad_up(&p, 1);
    CHECK(p.held[ARROW_UP] && !p.held[BTN_B], "A up: up=%d B=%d", p.held[ARROW_UP],
          p.held[BTN_B]);
    CHECK(p.releases[ARROW_UP] == 0, "A up emitted up off while the D-pad finger held it");

    pad_down_btn(&p, 2, BTN_START);
    CHECK(p.held[ARROW_UP] && p.held[BTN_START], "START down clears up");
    pad_up(&p, 2);
    CHECK(p.held[ARROW_UP], "START up clears up");

    pad_up(&p, 0);
    CHECK(!p.held[ARROW_UP], "lifting the D-pad finger leaves up on");
    CHECK(p.releases[ARROW_UP] == 1, "up went off %d times, want 1", p.releases[ARROW_UP]);

    /* 2. One-thumb D-pad kept: a small move holds the direction, a slide past
     * the switch distance reaches a diagonal, and lifting clears it. */
    memset(&p, 0, sizeof p);
    pad_down_dpad(&p, 0, DP_CX, DP_CY - 60.0f);
    CHECK(p.held[ARROW_UP], "slide case: landing on up did not hold up");
    pad_slide(&p, 0, DP_CX - 10.0f, DP_CY - 70.0f);
    CHECK(p.held[ARROW_UP] && !p.held[ARROW_LEFT], "small slide: up=%d left=%d",
          p.held[ARROW_UP], p.held[ARROW_LEFT]);
    pad_slide(&p, 0, DP_CX - 60.0f, DP_CY - 120.0f);
    CHECK(p.held[ARROW_UP] && p.held[ARROW_LEFT] && !p.held[ARROW_DOWN] &&
          !p.held[ARROW_RIGHT], "slide up-left: up=%d left=%d down=%d right=%d",
          p.held[ARROW_UP], p.held[ARROW_LEFT], p.held[ARROW_DOWN], p.held[ARROW_RIGHT]);
    pad_slide(&p, 0, DP_CX - 60.0f, DP_CY + 60.0f);
    CHECK(!p.held[ARROW_UP] && p.held[ARROW_LEFT] && p.held[ARROW_DOWN] &&
          !p.held[ARROW_RIGHT], "slide down-left: up=%d left=%d down=%d right=%d",
          p.held[ARROW_UP], p.held[ARROW_LEFT], p.held[ARROW_DOWN], p.held[ARROW_RIGHT]);
    pad_up(&p, 0);
    CHECK(!p.held[ARROW_UP] && !p.held[ARROW_DOWN] && !p.held[ARROW_LEFT] &&
          !p.held[ARROW_RIGHT], "release leaves arrows on");

    /* 3. Two fingers on the D-pad: two directions at once; lifting one leaves
     * the other's direction on. */
    memset(&p, 0, sizeof p);
    pad_down_dpad(&p, 0, DP_CX, DP_CY - 60.0f);         /* up */
    pad_down_dpad(&p, 1, DP_CX - 60.0f, DP_CY);         /* left */
    CHECK(p.held[ARROW_UP] && p.held[ARROW_LEFT] && !p.held[ARROW_DOWN] &&
          !p.held[ARROW_RIGHT], "two D-pad fingers: up=%d left=%d down=%d right=%d",
          p.held[ARROW_UP], p.held[ARROW_LEFT], p.held[ARROW_DOWN], p.held[ARROW_RIGHT]);
    pad_up(&p, 0);
    CHECK(!p.held[ARROW_UP] && p.held[ARROW_LEFT], "lift up finger: up=%d left=%d",
          p.held[ARROW_UP], p.held[ARROW_LEFT]);
    pad_up(&p, 1);
    CHECK(!p.held[ARROW_UP] && !p.held[ARROW_LEFT], "lift left finger: up=%d left=%d",
          p.held[ARROW_UP], p.held[ARROW_LEFT]);

    /* 4. Sliding one of two D-pad fingers only changes that finger's bits. */
    memset(&p, 0, sizeof p);
    pad_down_dpad(&p, 0, DP_CX, DP_CY - 60.0f);         /* up */
    pad_down_dpad(&p, 1, DP_CX - 60.0f, DP_CY);         /* left */
    pad_slide(&p, 1, DP_CX - 60.0f, DP_CY + 60.0f);     /* second finger -> down */
    CHECK(p.held[ARROW_UP] && p.held[ARROW_DOWN] && !p.held[ARROW_LEFT] &&
          !p.held[ARROW_RIGHT], "slide second finger: up=%d down=%d left=%d right=%d",
          p.held[ARROW_UP], p.held[ARROW_DOWN], p.held[ARROW_LEFT], p.held[ARROW_RIGHT]);

    /* 5. Same arrow from two fingers: held until both lift. */
    memset(&p, 0, sizeof p);
    pad_down_dpad(&p, 0, DP_CX, DP_CY - 60.0f);
    pad_down_dpad(&p, 1, DP_CX, DP_CY - 60.0f);
    pad_up(&p, 0);
    CHECK(p.held[ARROW_UP], "lifting one of two fingers on the same arrow cleared it");
    pad_up(&p, 1);
    CHECK(!p.held[ARROW_UP], "lifting both fingers left the arrow on");

    /* 6. Landing in a corner picks both directions; the pad's centre picks none. */
    memset(&p, 0, sizeof p);
    pad_down_dpad(&p, 0, DP_CX - 40.0f, DP_CY - 40.0f);
    CHECK(p.held[ARROW_UP] && p.held[ARROW_LEFT] && !p.held[ARROW_DOWN] &&
          !p.held[ARROW_RIGHT], "corner landing: up=%d left=%d down=%d right=%d",
          p.held[ARROW_UP], p.held[ARROW_LEFT], p.held[ARROW_DOWN], p.held[ARROW_RIGHT]);
    pad_up(&p, 0);
    CHECK(!p.held[ARROW_UP] && !p.held[ARROW_LEFT], "corner release: up=%d left=%d",
          p.held[ARROW_UP], p.held[ARROW_LEFT]);

    memset(&p, 0, sizeof p);
    pad_down_dpad(&p, 0, DP_CX + 5.0f, DP_CY - 5.0f);
    CHECK(!p.held[ARROW_UP] && !p.held[ARROW_DOWN] && !p.held[ARROW_LEFT] &&
          !p.held[ARROW_RIGHT], "centre landing picked a direction");

    /* 7. release_all() clears every finger and held control, D-pad included. */
    memset(&p, 0, sizeof p);
    pad_down_dpad(&p, 0, DP_CX, DP_CY - 60.0f);
    pad_down_btn(&p, 1, BTN_A);
    pad_release_all(&p);
    CHECK(touch_fingers_union(p.f, p.nf, kArrowCtrl) == 0, "union not empty after release_all");
    CHECK(!p.held[ARROW_UP] && !p.held[BTN_A], "release_all left up=%d A=%d",
          p.held[ARROW_UP], p.held[BTN_A]);

    if (failures) {
        printf("%d check(s) failed\n", failures);
        return 1;
    }
    printf("touch pad dpad: all checks passed\n");
    return 0;
}
