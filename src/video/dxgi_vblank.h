/* dxgi_vblank.c: follow the display the game window is on (Windows). */
#ifndef XBOX_DXGI_VBLANK_H
#define XBOX_DXGI_VBLANK_H
#if defined(_WIN32)
#include <windows.h>

/* Start the vblank thread for hwnd's display (RECOMP_VBLANK_SYNC=display). */
void xbox_DxgiVblankStart(HWND hwnd);
void xbox_DxgiVblankStop(void);
/* The window's display: its mode's rate, whether that rate is exact, and
 * whether it refreshes at our presents (1 VRR, 0 fixed, -1 not known yet).
 * 0 when the thread does not run or knows no rate. */
int  xbox_DxgiVblankDisplay(double *hz, int *exact, int *vrr);
#endif
#endif
