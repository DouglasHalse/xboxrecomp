/*
 * frame_vblank.c - each frame's emulated vblank on its way to the
 * presenter (vbl_fifo.h), on every platform: the title's port pushes it once
 * per present, the renderer pops one per flip and publishes the frame with
 * it (xbox_FramebufferPublishImageVbl). Only the Windows presenter paces
 * frames by it; elsewhere the value is carried and unused.
 */
#ifdef _WIN32
#include <windows.h>
#else
#include "platform/win32_compat.h"
#endif
#include "vbl_fifo.h"

static vbl_fifo s_vbl;

/* The kernel's clock (kernel_bridge.c qpc_now_ms): QueryPerformanceCounter,
 * which win32_compat maps to the monotonic clock off Windows. */
static double now_ms(void)
{
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

void xbox_FrameVblankPush(double ms)
{
    vbl_fifo_push(&s_vbl, ms);
}

/* The flipped frame's vblank; entries over 1.5 periods old are skipped
 * while a newer one waits (presents that made no flip). */
double xbox_FrameVblankPop(void)
{
    return vbl_fifo_pop(&s_vbl, now_ms(), 1.5 * 1000.0 / 60.0);
}

/* Drop what is queued (the backend found its entries stale). */
void xbox_FrameVblankFlush(void)
{
    s_vbl.head = s_vbl.tail;
}
