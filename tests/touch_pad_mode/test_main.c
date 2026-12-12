/* Host test for the on-screen pad's visibility rule
 * (src/video/touch_pad_policy.h).
 *
 * The rule is the whole of RECOMP_TOUCH_PAD=off/on/auto and the AUTO branch
 * that decides whether the pad is on screen by which input came last; the
 * drawing it feeds needs a phone. Every row below is a case from the field:
 * a pad plugged in mid-game, a pad used after a touch, a touch after the pad,
 * and a session long enough for SDL's millisecond clock to wrap.
 */
#include <stdio.h>

#include "../../src/video/touch_pad_policy.h"

static int failures;

static void check_mode(const char *v, int want)
{
    int got = touch_pad_mode_of(v);

    if (got != want) {
        printf("FAIL mode_of(%s) = %d, want %d\n", v ? v : "NULL", got, want);
        failures++;
    }
}

static void check_hidden(int mode, int attached, unsigned touched, unsigned used,
                         int want)
{
    int got = touch_pad_hidden(mode, attached, touched, used);

    if (got != want) {
        printf("FAIL hidden(mode %d, attached %d, touched %u, used %u) = %d, want %d\n",
               mode, attached, touched, used, got, want);
        failures++;
    }
}

int main(void)
{
    /* The launcher writes the strings the settings screen offers; a hand-typed
     * value must land on the same three modes. */
    check_mode(NULL, TOUCH_PAD_AUTO);
    check_mode("", TOUCH_PAD_AUTO);
    check_mode("auto", TOUCH_PAD_AUTO);
    check_mode("0", TOUCH_PAD_OFF);
    check_mode("off", TOUCH_PAD_OFF);
    check_mode("no", TOUCH_PAD_OFF);
    check_mode("1", TOUCH_PAD_ON);
    check_mode("on", TOUCH_PAD_ON);
    check_mode("yes", TOUCH_PAD_ON);
    check_mode("nonsense", TOUCH_PAD_AUTO);

    /* Off is off whatever is attached, on is on whatever is attached. */
    check_hidden(TOUCH_PAD_OFF, 0, 0, 0, 1);
    check_hidden(TOUCH_PAD_OFF, 1, 500, 900, 1);
    check_hidden(TOUCH_PAD_ON, 1, 500, 900, 0);
    check_hidden(TOUCH_PAD_ON, 0, 0, 0, 0);

    /* Auto: nothing attached, the pad is the only input there is. */
    check_hidden(TOUCH_PAD_AUTO, 0, 0, 0, 0);
    check_hidden(TOUCH_PAD_AUTO, 0, 500, 900, 0);

    /* Auto with a controller: hidden until the screen is touched, and hidden
     * again as soon as the controller is used after that. */
    check_hidden(TOUCH_PAD_AUTO, 1, 0, 0, 1);
    check_hidden(TOUCH_PAD_AUTO, 1, 100, 200, 1);
    check_hidden(TOUCH_PAD_AUTO, 1, 200, 100, 0);

    /* A session longer than 49.7 days wraps the tick: the later input still
     * wins. used is 256 ticks after the wrap, touched is 256 before it. */
    check_hidden(TOUCH_PAD_AUTO, 1, 0xFFFFFF00u, 0x00000100u, 1);
    check_hidden(TOUCH_PAD_AUTO, 1, 0x00000100u, 0xFFFFFF00u, 0);

    if (failures) {
        printf("%d check(s) failed\n", failures);
        return 1;
    }
    printf("touch pad mode: all checks passed\n");
    return 0;
}
