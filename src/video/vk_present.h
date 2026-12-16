/*
 * vk_present.h -- swapchain present hooks (Android).
 *
 * The Vulkan renderer can show frames straight on the window (a swapchain
 * image, gamma LUT in the fragment shader, 2D overlays composited over it)
 * instead of handing a full-frame CPU copy to the SDL_Renderer path. The port
 * installs `xbox_vk_present`; the presenter loop in fb_present_sdl.c then
 * creates no SDL_Renderer, asks attach() whether the window can be used, and
 * hands the overlay geometry and the CPU-drawn UI image to overlays().
 */
#ifndef XBOX_VK_PRESENT_H
#define XBOX_VK_PRESENT_H
#include <stdint.h>

/* One 2D overlay vertex: window pixels (top-left origin), uv, straight alpha. */
typedef struct { float x, y, u, v, r, g, b, a; } XbVkOvlVert;

typedef struct XbVkPresent {
    /* Make the surface and swapchain for this window now; 1 = frames will be
     * presented there (the presenter loop then skips SDL_CreateRenderer). */
    int  (*attach)(void *window, int w, int h);
    /* The window changed or went away (NULL): picked up at the next flip. */
    void (*window)(void *window, int w, int h);
    /* The frame's pixel size, for overlays drawn in frame pixels; 0 = unknown. */
    void (*frame_size)(int *w, int *h);
    /* The touch pad's disc texture: RGBA8 byte order, straight alpha. */
    void (*overlay_tex)(const uint32_t *rgba, int w, int h);
    /* One frame's overlays: textured triangles (uv over the overlay texture),
     * solid triangles, and the port's CPU-drawn UI image (frame pixels,
     * 0xAARRGGBB, alpha 0 = transparent) or NULL. */
    void (*overlays)(const XbVkOvlVert *tex, int ntex, const XbVkOvlVert *sol, int nsol,
                     const uint32_t *ui, int ui_w, int ui_h);
    /* Frames presented so far (the FPS overlay's counter). */
    unsigned (*frames)(void);
} XbVkPresent;

extern const XbVkPresent *xbox_vk_present;

#endif
