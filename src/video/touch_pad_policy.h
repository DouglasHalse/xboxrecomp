/* The on-screen pad's visibility rule, kept out of the drawing so a host test
 * can run it (tests/touch_pad_mode).
 *
 * RECOMP_TOUCH_PAD picks the mode:
 *   off  -- never drawn and never reported; the pad stays out of the pad report
 *   on   -- always drawn, even while a controller is attached and in use
 *   auto -- drawn while the last input was a touch on the screen (the default)
 */
#ifndef XBOX_TOUCH_PAD_POLICY_H
#define XBOX_TOUCH_PAD_POLICY_H

#include <stdint.h>
#include <string.h>

#define TOUCH_PAD_OFF   0
#define TOUCH_PAD_ON    1
#define TOUCH_PAD_AUTO  2

/* The mode a RECOMP_TOUCH_PAD value names. Anything unrecognised -- and no
 * value at all -- is AUTO, which is what the pad did before the mode existed
 * whenever no controller was around. */
static inline int touch_pad_mode_of(const char *v)
{
    if (!v || !v[0])
        return TOUCH_PAD_AUTO;
    if (v[0] == '0' || !strcmp(v, "off") || !strcmp(v, "no") || !strcmp(v, "false"))
        return TOUCH_PAD_OFF;
    if (v[0] == '1' || !strcmp(v, "on") || !strcmp(v, "yes") || !strcmp(v, "true"))
        return TOUCH_PAD_ON;
    return TOUCH_PAD_AUTO;
}

/* 1 while the pad is hidden. `touched_ms` and `used_ms` are the last touch on
 * the screen and the last input that was not a touch, in millisecond ticks, or
 * 0 when that kind of input has not happened yet. Two ticks a session apart
 * wrap, so they are compared as a signed difference. */
static inline int touch_pad_hidden(int mode, int attached,
                                   uint32_t touched_ms, uint32_t used_ms)
{
    if (mode == TOUCH_PAD_OFF)
        return 1;
    if (mode == TOUCH_PAD_ON)
        return 0;
    if (!attached)
        return 0;                   /* nothing to hide from */
    if (!touched_ms && !used_ms)
        return 1;                   /* controller there before any input: start hidden */
    return (int32_t)(used_ms - touched_ms) > 0;
}

#endif /* XBOX_TOUCH_PAD_POLICY_H */
