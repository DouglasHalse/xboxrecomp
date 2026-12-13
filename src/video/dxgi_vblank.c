/* Ported from xenophobentx/xboxrecomp (branch takedawn, MIT), 2026-10-26:
 * the DXGI vblank thread of src/video/fb_present_vulkan.c, without its
 * Vulkan, SDL and HDR parts.
 *
 * dxgi_vblank.c - Windows: follow the display the game window is on.
 *
 * A thread waits for each vertical blank of the window's output
 * (IDXGIOutput::WaitForVBlank) and feeds the returns to the model in
 * dxgi_vblank_model.h. On a fixed-rate display the model reports a refresh
 * grid with the mode's exact period (QueryDisplayConfig: 60000/1001 for
 * 59.94), which goes to the emulated vblank (xbox_VblankDisplayRefresh,
 * kernel_bridge.c: it locks to it where the rate is a multiple of 60 Hz).
 * Under variable refresh the returns are our own presents, so nothing is
 * reported and the vblank keeps its own 60.000 Hz, which the display then
 * follows. Once a second it looks at which monitor the window is on and at
 * that monitor's mode, so a window moved to another display (or a mode
 * change) is followed. The presenter reads the result with
 * xbox_DxgiVblankDisplay (fb_present.c's frame pacing).
 */
#if defined(_WIN32)
#define COBJMACROS
#include <windows.h>
#include <dxgi.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "dxgi_vblank_model.h"
#include "dxgi_vblank.h"

extern void xbox_VblankDisplayRefresh(double when_ms, double period_ms);

typedef HRESULT (WINAPI *dxgi_create_fn)(REFIID, void **);
static dxgi_create_fn s_create;
static volatile LONG  s_run;
static HWND           s_hwnd;
static volatile LONGLONG s_period_ns;   /* the mode's period; 0 unknown */
static volatile LONG  s_exact;
static volatile LONG  s_state = DVM_UNKNOWN;
static int            s_report = 1;   /* feed refreshes to the vblank grid */

static uint64_t mono_ns(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart)
        QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (uint64_t)((double)c.QuadPart * 1e9 / (double)f.QuadPart);
}

static IDXGIFactory1 *new_factory(void)
{
    static const GUID iid_factory1 = { 0x770aae78, 0xf26f, 0x4dba,
        { 0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87 } };
    IDXGIFactory1 *fac = NULL;
    if (!s_create || FAILED(s_create(&iid_factory1, (void **)&fac)))
        return NULL;
    return fac;
}

/* The DXGI output that shows monitor mon (a reference), or NULL. */
static IDXGIOutput *output_for(HMONITOR mon)
{
    IDXGIFactory1 *fac = new_factory();
    IDXGIOutput *found = NULL;
    UINT a, o;
    for (a = 0; fac && !found; a++) {
        IDXGIAdapter1 *ad = NULL;
        if (FAILED(IDXGIFactory1_EnumAdapters1(fac, a, &ad)) || !ad)
            break;
        for (o = 0; !found; o++) {
            IDXGIOutput *out = NULL;
            DXGI_OUTPUT_DESC od;
            if (FAILED(IDXGIAdapter1_EnumOutputs(ad, o, &out)) || !out)
                break;
            if (SUCCEEDED(IDXGIOutput_GetDesc(out, &od)) && od.Monitor == mon)
                found = out;
            else
                IDXGIOutput_Release(out);
        }
        IDXGIAdapter1_Release(ad);
    }
    if (fac)
        IDXGIFactory1_Release(fac);
    return found;
}

/* The refresh period of monitor mon's current mode: the exact rational from
 * QueryDisplayConfig (*exact 1), else EnumDisplaySettings' whole hertz
 * (*exact 0). 0 when neither says. */
static uint64_t mode_period(HMONITOR mon, int *exact, unsigned *num, unsigned *den)
{
    MONITORINFOEXW mi;
    DEVMODEW dm;
    UINT32 np = 0, nm = 0, i;
    DISPLAYCONFIG_PATH_INFO *paths = NULL;
    DISPLAYCONFIG_MODE_INFO *modes = NULL;
    uint64_t period = 0;
    int tries;

    *exact = 0;
    *num = *den = 0;
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    if (!GetMonitorInfoW(mon, (MONITORINFO *)&mi))
        return 0;
    for (tries = 0; tries < 3; tries++) {
        LONG rc;
        free(paths);
        free(modes);
        paths = NULL;
        modes = NULL;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS)
            break;
        paths = (DISPLAYCONFIG_PATH_INFO *)calloc(np ? np : 1, sizeof *paths);
        modes = (DISPLAYCONFIG_MODE_INFO *)calloc(nm ? nm : 1, sizeof *modes);
        if (!paths || !modes)
            break;
        rc = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths, &nm, modes, NULL);
        if (rc == ERROR_INSUFFICIENT_BUFFER)
            continue;
        if (rc != ERROR_SUCCESS)
            break;
        for (i = 0; i < np && !period; i++) {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME sn;
            DISPLAYCONFIG_RATIONAL r;
            UINT32 mi_idx;
            memset(&sn, 0, sizeof sn);
            sn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            sn.header.size = sizeof sn;
            sn.header.adapterId = paths[i].sourceInfo.adapterId;
            sn.header.id = paths[i].sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&sn.header) != ERROR_SUCCESS
                    || wcscmp(sn.viewGdiDeviceName, mi.szDevice))
                continue;
            r = paths[i].targetInfo.refreshRate;
            mi_idx = paths[i].targetInfo.modeInfoIdx;
            if (mi_idx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID && mi_idx < nm
                    && modes[mi_idx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET
                    && modes[mi_idx].targetMode.targetVideoSignalInfo.vSyncFreq.Numerator
                    && modes[mi_idx].targetMode.targetVideoSignalInfo.vSyncFreq.Denominator)
                r = modes[mi_idx].targetMode.targetVideoSignalInfo.vSyncFreq;
            if (r.Numerator && r.Denominator) {
                period = ((uint64_t)r.Denominator * 1000000000ull + r.Numerator / 2)
                         / r.Numerator;
                *num = r.Numerator;
                *den = r.Denominator;
                *exact = 1;
            }
        }
        break;
    }
    free(paths);
    free(modes);
    if (period < 2000000u || period > 50000000u) {
        period = 0;
        *exact = 0;
        memset(&dm, 0, sizeof dm);
        dm.dmSize = sizeof dm;
        if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)
                && dm.dmDisplayFrequency > 1 && dm.dmDisplayFrequency < 500) {
            period = 1000000000ull / dm.dmDisplayFrequency;
            *num = dm.dmDisplayFrequency;
            *den = 1;
        }
    }
    return period;
}

static void say_state(const dvm_model *m)
{
    double hz = m->period_ns ? 1e9 / (double)m->period_ns : 0;
    if (m->state == DVM_VRR)
        fprintf(stderr, "[PACING] display: variable refresh (%.2f Hz mode, its refreshes follow"
                " our presents: median step %.2f ms): the vblank runs on its own 60.000 Hz"
                " timer\n", hz, m->median_ns / 1e6);
    else if (m->state == DVM_FIXED && m->period_ns)
        fprintf(stderr, "[PACING] display: fixed refresh %.3f Hz (median step %.2f ms)\n",
                hz, m->median_ns / 1e6);
}

static DWORD WINAPI vblank_main(LPVOID param)
{
    IDXGIOutput *out = (IDXGIOutput *)param;
    HMONITOR mon = NULL;
    dvm_model *m = (dvm_model *)calloc(1, sizeof *m);
    uint64_t last = 0, look = 0;
    unsigned fails = 0, fast = 0;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    if (!m) {
        IDXGIOutput_Release(out);
        return 0;
    }
    dvm_reset(m, 0, 0);
    m->period_ns = ~0ull;                       /* read at the first look */
    while (InterlockedCompareExchange(&s_run, 1, 1)) {
        uint64_t t, when, per;
        int r;
        /* Once a second, and after a failed wait: the window's monitor and
         * its mode. A new output or a new rate starts the model over. */
        t = mono_ns();
        if (!look || t - look >= 1000000000ull || fails) {
            HMONITOR now_mon = MonitorFromWindow(s_hwnd, MONITOR_DEFAULTTONEAREST);
            int exact;
            unsigned num, den;
            uint64_t p;
            look = t;
            if (now_mon && now_mon != mon) {
                IDXGIOutput *o2 = output_for(now_mon);
                if (o2) {
                    if (mon)
                        fprintf(stderr, "[PACING] display: the window moved to another"
                                " monitor; the vblank follows that one\n");
                    IDXGIOutput_Release(out);
                    out = o2;
                    mon = now_mon;
                    m->period_ns = ~0ull;
                }
            }
            p = mode_period(mon, &exact, &num, &den);
            if (p != m->period_ns || exact != m->exact) {
                fprintf(stderr, "[PACING] display mode: %.3f Hz (%u/%u%s)\n",
                        p ? 1e9 / (double)p : 0.0, num, den,
                        exact ? ", QueryDisplayConfig" : p ? ", whole Hz only" : ", unknown");
                dvm_reset(m, p, exact);
                InterlockedExchange(&s_state, DVM_UNKNOWN);
                last = 0;
            }
            InterlockedExchange64(&s_period_ns, (LONGLONG)m->period_ns);
            InterlockedExchange(&s_exact, m->exact);
        }
        if (FAILED(IDXGIOutput_WaitForVBlank(out))) {
            /* A lost output (mode change, display off): back off, never spin.
             * Eight in a row and it is gone (a TV switched off and on, a
             * driver reset): find the window's output afresh at the next
             * look, and say nothing is known meanwhile -- the old rate and
             * kind held the presenter in a lock the grid no longer had. */
            Sleep(fails < 8 ? 16 : 250);
            if (++fails == 8) {
                mon = NULL;
                InterlockedExchange64(&s_period_ns, 0);
                InterlockedExchange(&s_state, DVM_UNKNOWN);
            }
            continue;
        }
        fails = 0;
        t = mono_ns();
        /* An output that is asleep answers at once, with success; no refresh
         * comes within half a millisecond of the last: three in a row is not
         * a display, so nothing is reported and the thread sleeps as for a
         * lost output, until a wait takes its time again. */
        if (last && t - last < 500000ull) {
            if (++fast >= 3) {
                Sleep(fast < 64 ? 16 : 250);
                last = mono_ns();
                continue;
            }
        } else {
            fast = 0;
        }
        last = t;
        r = dvm_refresh(m, t, &when, &per);
        InterlockedExchange(&s_state, m->state);
        if (r & DVM_CHANGED)
            say_state(m);
        /* RECOMP_PRESENT_TIMING=timed (the launcher's "variable refresh"):
         * the refreshes are our own presents at any rate, so they are not
         * fed to the grid -- at a 60 Hz mode they look like a fixed 60 Hz
         * display and the grid chased its own presents. */
        if ((r & DVM_REPORT) && s_report)
            xbox_VblankDisplayRefresh((double)when / 1e6, (double)per / 1e6);
    }
    free(m);
    IDXGIOutput_Release(out);
    return 0;
}

void xbox_DxgiVblankStart(HWND hwnd)
{
    HMODULE dll;
    IDXGIOutput *found;
    HANDLE th;
    const char *e = getenv("RECOMP_VBLANK_SYNC");

    if (!e || strcmp(e, "display") || InterlockedCompareExchange(&s_run, 0, 0))
        return;
    {
        const char *t = getenv("RECOMP_PRESENT_TIMING");
        s_report = !(t && !strcmp(t, "timed"));
    }
    dll = LoadLibraryA("dxgi.dll");
    s_create = dll ? (dxgi_create_fn)(void (*)(void))GetProcAddress(dll, "CreateDXGIFactory1")
                   : NULL;
    if (!s_create) {
        fprintf(stderr, "[PACING] vblank sync: no DXGI; the vblank keeps its own 60 Hz timer\n");
        return;
    }
    s_hwnd = hwnd;
    found = output_for(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST));
    if (!found) {
        fprintf(stderr, "[PACING] vblank sync: the window's monitor has no DXGI output; the"
                " vblank keeps its own 60 Hz timer\n");
        return;
    }
    InterlockedExchange(&s_run, 1);
    th = CreateThread(NULL, 0, vblank_main, found, 0, NULL);
    if (!th) {
        InterlockedExchange(&s_run, 0);
        IDXGIOutput_Release(found);
        return;
    }
    CloseHandle(th);
    fprintf(stderr, "[PACING] vblank sync: the emulated vblank follows the window's display"
            " on a fixed-rate 60/120/240 Hz mode, and its own 60 Hz under variable refresh"
            " (DXGI WaitForVBlank)\n");
}

void xbox_DxgiVblankStop(void)
{
    InterlockedExchange(&s_run, 0);
}

int xbox_DxgiVblankDisplay(double *hz, int *exact, int *vrr)
{
    LONGLONG p = InterlockedCompareExchange64(&s_period_ns, 0, 0);
    LONG st = InterlockedCompareExchange(&s_state, 0, 0);
    if (!InterlockedCompareExchange(&s_run, 1, 1) || p <= 0 || p == (LONGLONG)~0ull)
        return 0;
    *hz = 1e9 / (double)p;
    *exact = (int)InterlockedCompareExchange(&s_exact, 0, 0);
    *vrr = st == DVM_VRR ? 1 : st == DVM_FIXED ? 0 : -1;
    return 1;
}
#endif
