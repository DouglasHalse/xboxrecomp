/* D3D11 presentation for the framebuffer window (see gpu_present.c). */
#ifndef XBOX_GPU_PRESENT_H
#define XBOX_GPU_PRESENT_H
#if defined(_WIN32)
#include <windows.h>
#include <stdint.h>

int  gpu_present_enabled(void);                 /* RECOMP_D3D_PRESENT=1 */
int  gpu_present_init(HWND hwnd, uint32_t width, uint32_t height);
int  gpu_present_frame_gamma(const uint32_t *pixels, uint32_t width, uint32_t height, int gamma); /* gamma: apply the title's ramp on the GPU */
int  gpu_present_frame(const uint32_t *pixels); /* width*height B8G8R8A8; 0 = not shown (occluded) */
int  gpu_present_frame_size(const uint32_t *pixels, uint32_t width, uint32_t height);
int  gpu_present_active(void);
void gpu_present_capture(const char *path);   /* next presented image -> BMP */
void gpu_present_shutdown(void);
/* Present at a host time (gpu_present_now_ns's clock, QPC in ns; 0 = at once). */
int  gpu_present_frame_at(const uint32_t *pixels, uint32_t width, uint32_t height,
                          int gamma, uint64_t at_ns);
uint64_t gpu_present_now_ns(void);
/* The last frame on the glass (flip model): its present count and when. 0 = unknown. */
int  gpu_present_glass(uint32_t *present_count, uint64_t *glass_ns);
int  gpu_present_flip_model(void);
uint32_t gpu_present_last_count(void);
/* The last present: latency wait, upload+draw, wait for its time, Present (ms). */
void gpu_present_last_steps(double out[5]);
/* Frames shared with the renderer (see gpu_present.c): make four w x h
 * textures, their NT handles and this device's adapter LUID; 4 or 0. */
int  gpu_present_shared_claim(int i);
int  gpu_present_shared_make(uint32_t w, uint32_t h, void *handles[20], uint8_t luid[8]);
int  gpu_present_shared_at(int i, uint32_t w, uint32_t h, int gamma, uint64_t at_ns);
void gpu_present_shared_retire(int i);
void gpu_present_overlay(const uint32_t *px, uint32_t w, uint32_t h, uint32_t x, uint32_t y);   /* the swap chain's last present */
#endif
#endif
