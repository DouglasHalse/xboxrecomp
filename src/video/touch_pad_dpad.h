/* The on-screen pad's per-finger state and D-pad logic, kept out of
 * touch_pad.c so a host test can run them (tests/touch_pad_dpad).
 *
 * The pad's report is the union of every finger's controls. The D-pad is one
 * zone a finger slides across (touch_pad.c), so its directions live per finger
 * as a 4-bit mask and ride in that same union: another finger's press, move or
 * release recomputes the union and can never clear a direction a D-pad finger
 * still holds, and two D-pad fingers can hold two directions at once.
 */
#ifndef XBOX_TOUCH_PAD_DPAD_H
#define XBOX_TOUCH_PAD_DPAD_H

#include <math.h>
#include <stdint.h>

/* A D-pad finger's directions. */
#define TOUCH_DP_UP    1u
#define TOUCH_DP_DOWN  2u
#define TOUCH_DP_LEFT  4u
#define TOUCH_DP_RIGHT 8u

/* How far (fraction of the window height) a D-pad finger slides from where it
 * landed before the direction switches. */
#define TOUCH_DP_SWITCH 0.042f

/* One finger on the pad. `buttons` are control-index bits; a D-pad finger
 * holds its directions in `dpbits` and the point it landed on in dp_ox/dp_oy.
 * `id` is SDL_FingerID on the device. */
typedef struct {
    uint64_t id;
    int      ctrl;
    unsigned buttons;
    unsigned dpbits;
    float    dp_ox, dp_oy;
} touch_finger;

/* The direction a finger landing at (px, py) picks from the pad's centre
 * (cx, cy): corners included, nothing within 0.6 * sw of the centre. */
static inline unsigned touch_dpad_land_bits(float px, float py,
                                            float cx, float cy, float sw)
{
    unsigned bits = 0;

    if (py - cy <= -sw * 0.6f) bits |= TOUCH_DP_UP;
    if (py - cy >=  sw * 0.6f) bits |= TOUCH_DP_DOWN;
    if (px - cx <= -sw * 0.6f) bits |= TOUCH_DP_LEFT;
    if (px - cx >=  sw * 0.6f) bits |= TOUCH_DP_RIGHT;
    return bits;
}

/* A finger landed on the D-pad at (px, py) with its first direction `bits`. */
static inline void touch_dpad_land(touch_finger *f, unsigned bits,
                                   float px, float py)
{
    f->dp_ox = px;
    f->dp_oy = py;
    f->dpbits = bits;
}

/* A D-pad finger moved to (px, py). Past sw from where it landed the direction
 * is re-read from that displacement; inside it the direction holds. Returns 1
 * when the finger's directions changed. */
static inline int touch_dpad_slide(touch_finger *f, float px, float py, float sw)
{
    float dx = px - f->dp_ox, dy = py - f->dp_oy;
    unsigned bits = f->dpbits;

    if (fabsf(dx) >= sw || fabsf(dy) >= sw) {
        bits = 0;
        if (dx <= -sw) bits |= TOUCH_DP_LEFT; else if (dx >= sw) bits |= TOUCH_DP_RIGHT;
        if (dy <= -sw) bits |= TOUCH_DP_UP; else if (dy >= sw) bits |= TOUCH_DP_DOWN;
    }
    if (bits == f->dpbits)
        return 0;
    f->dpbits = bits;
    return 1;
}

/* Control-index bits a direction mask names; arrow_ctrl[d] is the control
 * index of the arrow for TOUCH_DP_ bit d, or -1 when the layout has none. */
static inline unsigned touch_dpad_ctrl_mask(unsigned dpbits,
                                            const int arrow_ctrl[4])
{
    unsigned mask = 0;
    int d;

    for (d = 0; d < 4; d++)
        if ((dpbits & (1u << d)) && arrow_ctrl[d] >= 0)
            mask |= 1u << arrow_ctrl[d];
    return mask;
}

/* The pad's control-index bits: every finger's own buttons unioned with the
 * directions its D-pad fingers hold. */
static inline unsigned touch_fingers_union(const touch_finger *f, int n,
                                           const int arrow_ctrl[4])
{
    unsigned all = 0;
    int i;

    for (i = 0; i < n; i++)
        all |= f[i].buttons | touch_dpad_ctrl_mask(f[i].dpbits, arrow_ctrl);
    return all;
}

#endif /* XBOX_TOUCH_PAD_DPAD_H */
