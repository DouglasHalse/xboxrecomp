/*
 * vblank_grid.h - the emulated vblank's grid (kernel_bridge.c's
 * kernel_vblank_tick): free at 60 Hz, or locked to a fixed display's
 * refreshes when the display runs at a whole multiple of 60 Hz (59.94,
 * 60, 120, 240 ...), so each guest frame lands on the same refresh phase.
 *
 * Pure arithmetic on host milliseconds (qpc_now_ms), no clock or lock of
 * its own: kernel_bridge.c holds the lock, tests/vblank_grid drives it.
 */
#ifndef XBOX_VBLANK_GRID_H
#define XBOX_VBLANK_GRID_H

typedef struct vg_grid {
    double nominal_ms;      /* 1000 / RECOMP_VBLANK_HZ */
    double next_ms;         /* the next edge; 0 = not started */
    double last_ms;         /* the last edge fired */
    double disp_ms;         /* the display's refresh period; 0 none */
    double anchor_ms;       /* a display refresh (the last report) */
    double report_ms;       /* host time of the last report */
    int    reports;         /* reports in a row on one period */
    int    mult;            /* refreshes per guest vblank; 0 = not a multiple */
    int    locked;          /* at the last vg_due */
} vg_grid;

void   vg_init(vg_grid *g, double hz);
/* One refresh of a fixed-rate display at when_ms, its period period_ms. */
void   vg_display_report(vg_grid *g, double when_ms, double period_ms);
/* 1 when an edge is due at now_ms (and the grid moves on), else 0. */
int    vg_due(vg_grid *g, double now_ms);
double vg_next_edge(const vg_grid *g);
double vg_last_edge(const vg_grid *g);
double vg_nearest_edge(const vg_grid *g, double t_ms);
int    vg_locked(const vg_grid *g, double now_ms);
double vg_period(const vg_grid *g);
/* A timer re-armed at now_ms by a tick that woke at fire_ms: the edge
 * after the tick's own (the last edge at or before fire_ms), even when that
 * has just passed (the timer then fires at once: the tick is caught up);
 * after a stall of more than two periods, the first edge after now_ms. */
double vg_snap_due(const vg_grid *g, double fire_ms, double now_ms);
/* The edge a tick that woke at fire_ms belongs to: the last at or before it. */
double vg_own_edge(const vg_grid *g, double fire_ms);

#endif
