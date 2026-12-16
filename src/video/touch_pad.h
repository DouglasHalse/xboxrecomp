/* On-screen controls for Android.
 *
 * The pad is drawn over the presented frame and reports as pad 0 through the
 * same XID report the USB gamepad path builds, so the title sees exactly what a
 * physical controller would send. Layout and look follow the LibertyRecomp
 * Android port's touch gamepad: translucent rings with coloured face labels, a
 * left analog stick, the D-pad beside it, and the shoulder/trigger/stick-click
 * cluster on the right.
 *
 * RECOMP_TOUCH_PAD picks when it is there, and it is a live choice:
 *   off  -- never drawn and never reported
 *   on   -- always drawn, even while a controller is attached and in use
 *   auto -- drawn while the last input was a touch on the screen (default):
 *           a controller that gets used takes it away, a touch brings it back
 *
 * Only built for Android (see src/video/CMakeLists.txt): the drawing needs the
 * SDL renderer the Android presenter owns.
 */
#ifndef XBOX_TOUCH_PAD_H
#define XBOX_TOUCH_PAD_H

#include <SDL2/SDL.h>

/* The modes, in the order touch_pad_set_mode takes them. */
#define TOUCH_PAD_OFF   0
#define TOUCH_PAD_ON    1
#define TOUCH_PAD_AUTO  2

/* Install the pad and hook it into the pad report, with the mode RECOMP_TOUCH_PAD
 * names. Safe to call once, from the thread that owns the window. */
void touch_pad_init(void);

/* Change the mode while the game runs, as the options screen does. Finishes the
 * change itself: the pad is gone, or on screen, when this returns. */
void touch_pad_set_mode(int mode);
int  touch_pad_mode(void);

/* Feed window input events, every one the presenter polls: the AUTO rule needs
 * to see the controller's events as much as the fingers'. `ren` may be NULL
 * when the window size was given to touch_pad_set_window_size (Vulkan present). */
void touch_pad_event(const SDL_Event *e, SDL_Renderer *ren);

/* Draw the pad over the current frame, before the present. */
void touch_pad_render(SDL_Renderer *ren);

/* The window's pixel size, for the Vulkan present path (no SDL_Renderer). */
void touch_pad_set_window_size(int w, int h);

/* The disc texture the circles sample: RGBA8 byte order, straight alpha
 * (128x128). */
const uint32_t *touch_pad_disc_pixels(int *w, int *h);

/* The pad as triangle lists for the Vulkan overlay (window pixels): textured
 * triangles (uv over the disc) and solid ones. Pointers stay valid until the
 * next call that rebuilds them. Returns 0 when the pad is not showing; bit 0
 * set when it is; bit 1 set when the geometry was rebuilt for this call (the
 * window or the pad state changed). */
typedef struct XbVkOvlVert XbVkOvlVertFwd;
int touch_pad_collect(int win_w, int win_h, const void **tex, int *ntex,
                      const void **sol, int *nsol);

/* 1 when the pad is showing. */
int touch_pad_enabled(void);

/* The pad's buttons and pressures in the shape a port screen reads them
 * (XInput bits for A B X Y). A screen driven only by xbox_ui_buttons would
 * otherwise never see the phone's own pad: the pad writes the emulated
 * device's report, and the host's button hook is a different path.
 * Returns 1 while the pad is up. */
int touch_pad_buttons(unsigned short *buttons, unsigned char *analog);


#endif /* XBOX_TOUCH_PAD_H */
