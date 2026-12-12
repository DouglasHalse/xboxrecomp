/**
 * Xbox Input Compatibility Layer
 *
 * Translates the Xbox controller API to a host gamepad backend.
 * Handles the structural differences between the Xbox gamepad
 * (analog buttons as bytes, separate trigger channels) and the host
 * (digital face buttons, trigger axes).
 *
 *   _WIN32 -> Windows XInput
 *   POSIX  -> SDL2 GameController
 */

#include "xinput_xbox.h"
#include "keyboard.h"
#if defined(__ANDROID__)
#include "../video/touch_pad.h"   /* the phone's own pad, for the hook above */
#endif
#include "../video/ui_overlay.h"   /* a port screen may swallow the pad buttons */
#include "mkb_input.h"
#include "input_map.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(__ANDROID__)
#include <android/log.h>
#else
/* The desktop hosts have no logcat; the same line goes to stderr, which is
 * where a bench run reads it. */
#define ANDROID_LOG_INFO 4
#define __android_log_print(prio, tag, ...) \
    do { (void)(prio); fprintf(stderr, "%s: ", tag); \
         fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)
#endif
#include <stdio.h>

/* ---- bindings: keys.ini ---------------------------------------------------
 *
 * Every control's keyboard key and controller source, with today's defaults,
 * overridable from keys.ini in the working directory (RECOMP_KEYS=<file>
 * names another; the launcher's Controls window writes it). One binding per
 * line, '#' or ';' starts a comment:
 *
 *   a = Space              keyboard: a letter/digit, Enter Space Backspace
 *   start = Enter          Tab Shift Ctrl Alt Esc Up Down Left Right Home End
 *   lstick_left = Left     PageUp PageDown Insert Delete Numpad0-9 F1-F24,
 *                          Comma Period Minus Equals Semicolon Slash Backslash
 *                          Quote Grave LBracket RBracket CapsLock Pause
 *                          Multiply Add Subtract Decimal Divide, 0xNN, none
 *   pad.black = rb         controller: up down left right start back ls rs
 *   pad.lstick_left = left  a b x y lb rb lt rt, lstick_left/right/up/down,
 *   pad.a = rt              rstick_left/right/up/down, none
 *
 * Controls (the Xbox pad): up down left right start back ls rs a b x y black
 * white lt rt, lstick_left/right/up/down, rstick_left/right/up/down. Any
 * controller input can drive any control: a stick direction bound to a
 * stick keeps its analog value, to a button or trigger it is full / the
 * trigger's travel; a button bound to a stick direction is pressed past
 * half way (analog buttons ramp from the stick's dead zone). Read once, the
 * first time input is asked for; each line is logged. */
enum { C_UP, C_DOWN, C_LEFT, C_RIGHT, C_START, C_BACK, C_LS, C_RS,
       C_A, C_B, C_X, C_Y, C_BLACK, C_WHITE, C_LT, C_RT,
       C_LSL, C_LSR, C_LSD, C_LSU, C_RSL, C_RSR, C_RSD, C_RSU, C_COUNT };
static const char *const k_ctl[C_COUNT] = {
    "up", "down", "left", "right", "start", "back", "ls", "rs",
    "a", "b", "x", "y", "black", "white", "lt", "rt",
    "lstick_left", "lstick_right", "lstick_down", "lstick_up",
    "rstick_left", "rstick_right", "rstick_down", "rstick_up" };
/* VK codes (numeric: the SDL build has no winuser.h); 0 = no key */
static int s_key[C_COUNT] = {
    0x26, 0x28, 0x25, 0x27, 0x0D, 0x08, 0x10, 0x11,
    'Z', 'X', 'A', 'S', 'E', 'Q', '1', '3',
    0x64, 0x66, 0x62, 0x68, 'J', 'L', 'K', 'I' };
/* Controller inputs: the host pad's buttons, triggers and the eight stick
 * half-axes (in the same order as the stick controls), then none. */
enum { P_UP, P_DOWN, P_LEFT, P_RIGHT, P_START, P_BACK, P_LS, P_RS,
       P_A, P_B, P_X, P_Y, P_LB, P_RB, P_LT, P_RT,
       P_LSL, P_LSR, P_LSD, P_LSU, P_RSL, P_RSR, P_RSD, P_RSU, P_NONE, P_COUNT };
static const char *const k_src[P_COUNT] = {
    "up", "down", "left", "right", "start", "back", "ls", "rs",
    "a", "b", "x", "y", "lb", "rb", "lt", "rt",
    "lstick_left", "lstick_right", "lstick_down", "lstick_up",
    "rstick_left", "rstick_right", "rstick_down", "rstick_up", "none" };
static int s_pad[C_COUNT] = {
    P_UP, P_DOWN, P_LEFT, P_RIGHT, P_START, P_BACK, P_LS, P_RS,
    P_A, P_B, P_X, P_Y, P_LB, P_RB, P_LT, P_RT,
    P_LSL, P_LSR, P_LSD, P_LSU, P_RSL, P_RSR, P_RSD, P_RSU };

static int key_code(const char *n)
{
    static const struct { const char *n; int vk; } t[] = {
        {"enter", 0x0D}, {"return", 0x0D}, {"space", 0x20}, {"backspace", 0x08},
        {"tab", 0x09}, {"shift", 0x10}, {"ctrl", 0x11}, {"control", 0x11},
        {"alt", 0x12}, {"esc", 0x1B}, {"escape", 0x1B}, {"up", 0x26},
        {"down", 0x28}, {"left", 0x25}, {"right", 0x27}, {"home", 0x24},
        {"end", 0x23}, {"pageup", 0x21}, {"pagedown", 0x22}, {"insert", 0x2D},
        {"delete", 0x2E}, {"capslock", 0x14}, {"pause", 0x13},
        {"comma", 0xBC}, {"period", 0xBE}, {"minus", 0xBD}, {"equals", 0xBB},
        {"plus", 0xBB}, {"semicolon", 0xBA}, {"slash", 0xBF}, {"backslash", 0xDC},
        {"quote", 0xDE}, {"grave", 0xC0}, {"lbracket", 0xDB}, {"rbracket", 0xDD},
        {"multiply", 0x6A}, {"add", 0x6B}, {"subtract", 0x6D}, {"decimal", 0x6E},
        {"divide", 0x6F},
    };
    size_t i;
    if (n[0] && !n[1]) {
        char c = n[0];
        if (c >= 'a' && c <= 'z') return c - 'a' + 'A';
        if (c >= '0' && c <= '9') return c;
        return 0;
    }
    if (n[0] == '0' && n[1] == 'x') return (int)strtol(n, NULL, 16) & 0xFF;
    if (!strncmp(n, "numpad", 6) && n[6] >= '0' && n[6] <= '9' && !n[7]) return 0x60 + n[6] - '0';
    if (n[0] == 'f' && n[1] >= '1' && n[1] <= '9') {
        int k = atoi(n + 1);
        if (k >= 1 && k <= 24) return 0x6F + k;
    }
    for (i = 0; i < sizeof t / sizeof t[0]; i++)
        if (!strcmp(n, t[i].n)) return t[i].vk;
    return 0;
}

static void bindings_load(void)
{
    static int done;
    const char *path;
    char line[256];
    FILE *f;
    int n = 0;
    if (done)
        return;
    done = 1;
    path = getenv("RECOMP_KEYS");
    if (!path || !*path)
        path = "keys.ini";
    if (!(f = fopen(path, "r")))
        return;
    while (fgets(line, sizeof line, f)) {
        char *p, *name, *val, *e;
        int i, c = -1, pad = 0;
        for (p = line; *p; p++) {
            if (*p == '#' || *p == ';' || *p == '\r' || *p == '\n') { *p = 0; break; }
            if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
        }
        if (!(e = strchr(line, '=')))
            continue;
        *e = 0;
        name = line; val = e + 1;
        while (*name == ' ' || *name == '\t') name++;
        while (*val == ' ' || *val == '\t') val++;
        for (e = name + strlen(name); e > name && (e[-1] == ' ' || e[-1] == '\t'); ) *--e = 0;
        for (e = val + strlen(val); e > val && (e[-1] == ' ' || e[-1] == '\t'); ) *--e = 0;
        if (!strncmp(name, "pad.", 4)) { pad = 1; name += 4; }
        for (i = 0; i < C_COUNT; i++)
            if (!strcmp(name, k_ctl[i])) { c = i; break; }
        if (c < 0) {
            fprintf(stderr, "[INPUT] %s: unknown control \"%s%s\"\n", path, pad ? "pad." : "", name);
            continue;
        }
        if (pad) {
            int src = -1;
            for (i = 0; i < P_COUNT; i++)
                if (!strcmp(val, k_src[i])) { src = i; break; }
            if (src < 0) {
                fprintf(stderr, "[INPUT] %s: unknown controller input \"%s\"\n", path, val);
                continue;
            }
            s_pad[c] = src;
        } else {
            int vk = strcmp(val, "none") ? key_code(val) : 0;
            if (!vk && strcmp(val, "none")) {
                fprintf(stderr, "[INPUT] %s: unknown key \"%s\"\n", path, val);
                continue;
            }
            s_key[c] = vk;
        }
        fprintf(stderr, "[INPUT] %s%s = %s\n", pad ? "pad." : "", name, val);
        n++;
    }
    fclose(f);
    fprintf(stderr, "[INPUT] %s: %d binding(s)\n", path, n);
    fflush(stderr);
}

/* The host pad's inputs as 0..32767 each: buttons 0 or 32767, triggers
 * 0..255 scaled, each stick half-axis its deflection that way. */
static void raw_stick(int *raw, int neg_i, int pos_i, int v)
{
    raw[neg_i] = v < 0 ? (v <= -32767 ? 32767 : -v) : 0;
    raw[pos_i] = v > 0 ? (v >= 32767 ? 32767 : v) : 0;
}

/* The Xbox pad state from the host inputs, through the bindings. */
static void pad_apply(const int *raw, XBOX_INPUT_STATE *st)
{
    static const WORD dig[8] = {
        XBOX_GAMEPAD_DPAD_UP, XBOX_GAMEPAD_DPAD_DOWN, XBOX_GAMEPAD_DPAD_LEFT,
        XBOX_GAMEPAD_DPAD_RIGHT, XBOX_GAMEPAD_START, XBOX_GAMEPAD_BACK,
        XBOX_GAMEPAD_LEFT_THUMB, XBOX_GAMEPAD_RIGHT_THUMB };
    static const int ana[8] = {
        XBOX_BUTTON_A, XBOX_BUTTON_B, XBOX_BUTTON_X, XBOX_BUTTON_Y,
        XBOX_BUTTON_BLACK, XBOX_BUTTON_WHITE, XBOX_BUTTON_LTRIGGER, XBOX_BUTTON_RTRIGGER };
    int mag[8], c;
    WORD w = 0;
    bindings_load();
    for (c = C_UP; c <= C_RS; c++) {
        int src = s_pad[c], v = raw[src];
        if (v > (src >= P_LSL && src <= P_RSU ? 16384 : 30 * 128))
            w |= dig[c];
    }
    st->Gamepad.wButtons = w;
    for (c = C_A; c <= C_RT; c++) {
        int src = s_pad[c], v = raw[src];
        if (src >= P_LSL && src <= P_RSU)        /* from the stick's dead zone up */
            v = v <= 8000 ? 0 : (v - 8000) * 255 / (32767 - 8000);
        else
            v = v >= 32767 ? 255 : v / 128;
        st->Gamepad.bAnalogButtons[ana[c - C_A]] = (BYTE)(v > 255 ? 255 : v);
    }
    for (c = C_LSL; c <= C_RSU; c++)
        mag[c - C_LSL] = raw[s_pad[c]];
#define AXIS(neg, pos) (SHORT)((mag[pos] - mag[neg]) > 32767 ? 32767 : (mag[pos] - mag[neg]) < -32767 ? -32767 : (mag[pos] - mag[neg]))
    st->Gamepad.sThumbLX = AXIS(0, 1);
    st->Gamepad.sThumbLY = AXIS(2, 3);
    st->Gamepad.sThumbRX = AXIS(4, 5);
    st->Gamepad.sThumbRY = AXIS(6, 7);
#undef AXIS
}

/* The keyboard (RECOMP_KEYBOARD=1) through the keys.ini bindings above,
 * resolved by input_map over keyboard.c's key table (which the windows
 * record). Returns 0 with the keyboard off. */
static int kb_poll(XBOX_INPUT_STATE *out)
{
    static const uint8_t ctl[C_COUNT] = {
        INPUT_DPAD_UP, INPUT_DPAD_DOWN, INPUT_DPAD_LEFT, INPUT_DPAD_RIGHT,
        INPUT_START, INPUT_BACK, INPUT_LEFT_THUMB, INPUT_RIGHT_THUMB,
        INPUT_A, INPUT_B, INPUT_X, INPUT_Y, INPUT_BLACK, INPUT_WHITE,
        INPUT_LEFT_TRIGGER, INPUT_RIGHT_TRIGGER,
        INPUT_LSTICK_LEFT, INPUT_LSTICK_RIGHT, INPUT_LSTICK_DOWN, INPUT_LSTICK_UP,
        INPUT_RSTICK_LEFT, INPUT_RSTICK_RIGHT, INPUT_RSTICK_DOWN, INPUT_RSTICK_UP };
    static int on = -1;
    static DWORD packet;
    InputBindings b;
    uint8_t down[INPUT_KEY_COUNT];
    int c, vk;
    if (on < 0) {
        const char *v = getenv("RECOMP_KEYBOARD");
        on = v && *v && *v != '0';
    }
    if (!on)
        return 0;
    bindings_load();
    memset(&b, 0, sizeof b);
    b.diagonal = INPUT_DIAGONAL_FULL;
    for (c = 0; c < C_COUNT; c++)
        if (s_key[c]) {
            b.key[ctl[c]][0] = (uint8_t)s_key[c];
            b.count[ctl[c]] = 1;
        }
    for (vk = 0; vk < INPUT_KEY_COUNT; vk++)
        down[vk] = (uint8_t)xbox_FramebufferKeyDown(vk);
    memset(out, 0, sizeof *out);
    xbox_InputMap_KeysResolve(&b, down, &out->Gamepad);
    /* The title's input layer looks for button edges, so the packet number
     * has to move whenever the state does or a press is never noticed. */
    out->dwPacketNumber = ++packet;
    return 1;
}

/* RECOMP_NO_HOST_PAD=1: ignore the machine's real controllers (scripted
 * test runs, so a pad in someone's hands does not steer them; scripted
 * presses and the keyboard still work). */
static int host_pads_off(void)
{
    static int off = -1;
    if (off < 0) {
        const char *v = getenv("RECOMP_NO_HOST_PAD");
        off = v && *v && *v != '0';
    }
    return off;
}


/* Merge the keyboard on top of a pad on port 0 rather than only standing in
 * for a missing one.
 *
 * The first version put the keyboard behind XInput's failure, on the
 * assumption that with nothing plugged in the call would fail. It does
 * not: under Wine XInputGetState returns ERROR_SUCCESS and a gamepad
 * with every button at rest, so the fallback was unreachable and
 * pressing a key did nothing at all.
 *
 * Merging is also the better rule. A real pad keeps working -- its
 * buttons are already in pState and the keyboard only adds to them --
 * and there is no special case left to get wrong. */
static void keyboard_merge(XBOX_INPUT_STATE *pState)
{
    XBOX_INPUT_STATE kb;
    int i;

    if (!kb_poll(&kb))
        return;
    pState->Gamepad.wButtons |= kb.Gamepad.wButtons;
    for (i = 0; i < 8; i++)
        if (kb.Gamepad.bAnalogButtons[i] > pState->Gamepad.bAnalogButtons[i])
            pState->Gamepad.bAnalogButtons[i] = kb.Gamepad.bAnalogButtons[i];
    if (kb.Gamepad.sThumbLX) pState->Gamepad.sThumbLX = kb.Gamepad.sThumbLX;
    if (kb.Gamepad.sThumbLY) pState->Gamepad.sThumbLY = kb.Gamepad.sThumbLY;
    if (kb.Gamepad.sThumbRX) pState->Gamepad.sThumbRX = kb.Gamepad.sThumbRX;
    if (kb.Gamepad.sThumbRY) pState->Gamepad.sThumbRY = kb.Gamepad.sThumbRY;
    /* The input layer records edges, so an unchanged packet number is
     * read as the same state and the press never happens. */
    pState->dwPacketNumber = kb.dwPacketNumber;
}

/* xbox_InputSetBlocked: while a host-side menu is open (a title's settings
 * overlay) the guest sees every pad at rest; the menu reads the devices
 * itself. Pad injections (xbox_PadInject / xbox_PadAuto) are not affected.
 * The backends' xbox_InputGetState is renamed here and wrapped at the end. */
static volatile int s_input_blocked;

void xbox_InputSetBlocked(int on)
{
    s_input_blocked = on != 0;
}

#define xbox_InputGetState input_get_state_impl
DWORD input_get_state_impl(DWORD dwPort, XBOX_INPUT_STATE *pState);

/* ======================================================================== */
#if defined(_WIN32)
/* ====================  XInput backend  ================================== */
/* ======================================================================== */

#include <xinput.h>
#pragma comment(lib, "xinput.lib")

static BOOL  g_controller_connected[XBOX_MAX_CONTROLLERS] = { FALSE };
static DWORD g_last_packet[XBOX_MAX_CONTROLLERS] = { 0 };

/* The keyboard on port 0 (RECOMP_KEYBOARD=1) comes from keyboard.c, shared
 * with the SDL backend; the GDI window in fb_present.c records the keys. */

void xbox_InputInit(void)
{
    for (DWORD i = 0; i < XBOX_MAX_CONTROLLERS; i++) {
        XINPUT_STATE state;
        DWORD result = XInputGetState(i, &state);
        g_controller_connected[i] = (result == ERROR_SUCCESS);
    }
}

DWORD xbox_InputGetState(DWORD dwPort, XBOX_INPUT_STATE *pState)
{
    XINPUT_STATE xi_state = {0};
    DWORD result;

    if (dwPort >= XBOX_MAX_CONTROLLERS || !pState)
        return ERROR_DEVICE_NOT_CONNECTED;

    result = host_pads_off() ? ERROR_DEVICE_NOT_CONNECTED : XInputGetState(dwPort, &xi_state);
    if (result != ERROR_SUCCESS) {
        g_controller_connected[dwPort] = FALSE;
        if (dwPort == 0) {
            /* Keyboard and mouse stand in for an absent pad, so the game is
             * playable with no controller plugged in. */
            int kb;
            memset(pState, 0, sizeof *pState);
            kb = kb_poll(pState);
            if (mkb_merge(dwPort, pState))
                g_controller_connected[dwPort] = TRUE;
            if (kb || mkb_enabled())
                return ERROR_SUCCESS;
        }
        return result;
    }

    g_controller_connected[dwPort] = TRUE;
    g_last_packet[dwPort] = xi_state.dwPacketNumber;

    memset(pState, 0, sizeof(XBOX_INPUT_STATE));
    pState->dwPacketNumber = xi_state.dwPacketNumber;
    /* Through the bindings (keys.ini pad.<control>); by default the
     * usual layout: shoulders = black (LB) / white (RB), sticks = sticks. */
    {
        static const WORD bit[P_LT] = {
            XINPUT_GAMEPAD_DPAD_UP, XINPUT_GAMEPAD_DPAD_DOWN, XINPUT_GAMEPAD_DPAD_LEFT,
            XINPUT_GAMEPAD_DPAD_RIGHT, XINPUT_GAMEPAD_START, XINPUT_GAMEPAD_BACK,
            XINPUT_GAMEPAD_LEFT_THUMB, XINPUT_GAMEPAD_RIGHT_THUMB, XINPUT_GAMEPAD_A,
            XINPUT_GAMEPAD_B, XINPUT_GAMEPAD_X, XINPUT_GAMEPAD_Y,
            XINPUT_GAMEPAD_LEFT_SHOULDER, XINPUT_GAMEPAD_RIGHT_SHOULDER };
        const XINPUT_GAMEPAD *g = &xi_state.Gamepad;
        int raw[P_COUNT] = {0}, i;
        for (i = 0; i < P_LT; i++)
            raw[i] = (g->wButtons & bit[i]) ? 32767 : 0;
        raw[P_LT] = g->bLeftTrigger * 128;
        raw[P_RT] = g->bRightTrigger * 128;
        raw_stick(raw, P_LSL, P_LSR, g->sThumbLX);
        raw_stick(raw, P_LSD, P_LSU, g->sThumbLY);
        raw_stick(raw, P_RSL, P_RSR, g->sThumbRX);
        raw_stick(raw, P_RSD, P_RSU, g->sThumbRY);
        pad_apply(raw, pState);
    }

    if (dwPort == 0)
        keyboard_merge(pState);

    /* Mouse+keyboard merges on top of a real pad too: the mouse owns the
     * aim stick while it is moving, WASD owns movement while held. */
    if (dwPort == 0)
        mkb_merge(dwPort, pState);

    return ERROR_SUCCESS;
}

DWORD xbox_InputSetState(DWORD dwPort, const XBOX_VIBRATION *pVibration)
{
    XINPUT_VIBRATION xi_vib;

    if (dwPort >= XBOX_MAX_CONTROLLERS || !pVibration)
        return ERROR_DEVICE_NOT_CONNECTED;
    if (host_pads_off())                /* scripted runs: no rumble on someone's pad */
        return ERROR_DEVICE_NOT_CONNECTED;

    xi_vib.wLeftMotorSpeed = pVibration->wLeftMotorSpeed;
    xi_vib.wRightMotorSpeed = pVibration->wRightMotorSpeed;
    return XInputSetState(dwPort, &xi_vib);
}

BOOL xbox_InputIsConnected(DWORD dwPort)
{
    if (dwPort >= XBOX_MAX_CONTROLLERS) return FALSE;
    return g_controller_connected[dwPort];
}

DWORD xbox_InputGetCapabilities(DWORD dwPort, DWORD dwFlags, XBOX_INPUT_CAPABILITIES *pCaps)
{
    XINPUT_CAPABILITIES xi_caps;
    DWORD result;

    if (dwPort >= XBOX_MAX_CONTROLLERS || !pCaps)
        return ERROR_DEVICE_NOT_CONNECTED;

    result = XInputGetCapabilities(dwPort, dwFlags, &xi_caps);
    if (result != ERROR_SUCCESS) return result;

    memset(pCaps, 0, sizeof(XBOX_INPUT_CAPABILITIES));
    pCaps->Type = xi_caps.Type;
    pCaps->SubType = xi_caps.SubType;
    pCaps->Flags = xi_caps.Flags;
    return ERROR_SUCCESS;
}

/* ======================================================================== */
#else /* !_WIN32 */
/* ====================  SDL2 GameController backend  ===================== */
/* ======================================================================== */

#if defined(__EMSCRIPTEN__)
/* Browser: the page polls the Gamepad API (standard mapping) and hands each
 * pad's state to web_pad(); a few SDL GameController names are shimmed over
 * that so the code below serves both. */
#include <emscripten.h>

enum {
    SDL_CONTROLLER_BUTTON_A, SDL_CONTROLLER_BUTTON_B, SDL_CONTROLLER_BUTTON_X,
    SDL_CONTROLLER_BUTTON_Y, SDL_CONTROLLER_BUTTON_BACK, SDL_CONTROLLER_BUTTON_GUIDE,
    SDL_CONTROLLER_BUTTON_START, SDL_CONTROLLER_BUTTON_LEFTSTICK,
    SDL_CONTROLLER_BUTTON_RIGHTSTICK, SDL_CONTROLLER_BUTTON_LEFTSHOULDER,
    SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, SDL_CONTROLLER_BUTTON_DPAD_UP,
    SDL_CONTROLLER_BUTTON_DPAD_DOWN, SDL_CONTROLLER_BUTTON_DPAD_LEFT,
    SDL_CONTROLLER_BUTTON_DPAD_RIGHT
};
enum {
    SDL_CONTROLLER_AXIS_LEFTX, SDL_CONTROLLER_AXIS_LEFTY, SDL_CONTROLLER_AXIS_RIGHTX,
    SDL_CONTROLLER_AXIS_RIGHTY, SDL_CONTROLLER_AXIS_TRIGGERLEFT,
    SDL_CONTROLLER_AXIS_TRIGGERRIGHT
};
#define SDL_INIT_GAMECONTROLLER 0x2000u

typedef struct {
    volatile int      attached;
    volatile uint32_t buttons;              /* bit = SDL_CONTROLLER_BUTTON_* */
    volatile int16_t  axis[6];              /* SDL ranges: sticks +-32767, y down */
} SDL_GameController;

static SDL_GameController s_web_pads[XBOX_MAX_CONTROLLERS];

/* Called from the page (main browser thread). */
EMSCRIPTEN_KEEPALIVE void web_pad(int port, int attached, uint32_t buttons,
                                  int lx, int ly, int rx, int ry, int lt, int rt)
{
    SDL_GameController *c;
    if (port < 0 || port >= XBOX_MAX_CONTROLLERS)
        return;
    c = &s_web_pads[port];
    c->buttons = buttons;
    c->axis[0] = (int16_t)lx; c->axis[1] = (int16_t)ly;
    c->axis[2] = (int16_t)rx; c->axis[3] = (int16_t)ry;
    c->axis[4] = (int16_t)lt; c->axis[5] = (int16_t)rt;
    c->attached = attached;
}

static int SDL_NumJoysticks(void) { return XBOX_MAX_CONTROLLERS; }
static int SDL_IsGameController(int i) { (void)i; return 1; }
static SDL_GameController *SDL_GameControllerOpen(int i) { return &s_web_pads[i]; }
static unsigned SDL_WasInit(unsigned f) { return f; }
static int SDL_InitSubSystem(unsigned f) { (void)f; return 0; }
static void SDL_GameControllerUpdate(void) {}
static int SDL_GameControllerGetAttached(SDL_GameController *c) { return c->attached; }
static int SDL_GameControllerGetButton(SDL_GameController *c, int b)
{
    return (c->buttons >> b) & 1u;
}
static int16_t SDL_GameControllerGetAxis(SDL_GameController *c, int a) { return c->axis[a]; }
static int SDL_GameControllerRumble(SDL_GameController *c, uint16_t lo, uint16_t hi,
                                    uint32_t ms)
{
    (void)c; (void)lo; (void)hi; (void)ms;   /* no rumble in the page yet */
    return 0;
}
/* What the hotplug code below asks of SDL: one pad per slot, always there. */
typedef int SDL_JoystickID;
typedef SDL_GameController SDL_Joystick;
typedef struct { volatile int value; } SDL_atomic_t;
#define SDL_HINT_NO_SIGNAL_HANDLERS "SDL_NO_SIGNAL_HANDLERS"
static void SDL_AtomicSet(SDL_atomic_t *a, int v) { a->value = v; }
static int SDL_AtomicGet(SDL_atomic_t *a) { return a->value; }
static void SDL_LockJoysticks(void) {}
static void SDL_UnlockJoysticks(void) {}
static int SDL_SetHint(const char *n, const char *v) { (void)n; (void)v; return 1; }
static SDL_Joystick *SDL_GameControllerGetJoystick(SDL_GameController *c) { return c; }
static SDL_JoystickID SDL_JoystickInstanceID(SDL_Joystick *j) { return (int)(j - s_web_pads); }
static SDL_JoystickID SDL_JoystickGetDeviceInstanceID(int i) { return i; }
static void SDL_GameControllerClose(SDL_GameController *c) { (void)c; }
#else
#include <SDL.h>
#endif

static SDL_GameController *g_pads[XBOX_MAX_CONTROLLERS];
static BOOL  g_controller_connected[XBOX_MAX_CONTROLLERS];
static DWORD g_packet[XBOX_MAX_CONTROLLERS];

/* Set while the framebuffer window's main thread pumps SDL events
 * (src/video/fb_present_sdl.c). The pump already updates the controllers,
 * and SDL_GameControllerUpdate pumps events itself, which on macOS must only
 * happen on the main thread; so then this side only reads them. */
static SDL_atomic_t g_main_pump;

void xbox_InputSetMainPump(int on)
{
    SDL_AtomicSet(&g_main_pump, on);
}

static void update_controllers(void)
{
    if (!SDL_AtomicGet(&g_main_pump))
        SDL_GameControllerUpdate();
}

static int controller_is_open_locked(SDL_JoystickID instance_id)
{
    for (int slot = 0; slot < XBOX_MAX_CONTROLLERS; slot++) {
        if (g_pads[slot]) {
            SDL_Joystick *joystick = SDL_GameControllerGetJoystick(g_pads[slot]);
            if (joystick && SDL_JoystickInstanceID(joystick) == instance_id)
                return 1;
        }
    }
    return 0;
}

static void refresh_controllers_locked(void)
{
    int count;

    for (int slot = 0; slot < XBOX_MAX_CONTROLLERS; slot++) {
        if (g_pads[slot] && !SDL_GameControllerGetAttached(g_pads[slot])) {
            SDL_GameControllerClose(g_pads[slot]);
            g_pads[slot] = NULL;
            g_controller_connected[slot] = FALSE;
        }
    }

    count = SDL_NumJoysticks();
    for (int i = 0; i < count; i++) {
        SDL_GameController *controller;
        SDL_JoystickID instance_id;
        int slot;

        if (!SDL_IsGameController(i))
            continue;
        instance_id = SDL_JoystickGetDeviceInstanceID(i);
        if (instance_id < 0 || controller_is_open_locked(instance_id))
            continue;
        for (slot = 0; slot < XBOX_MAX_CONTROLLERS; slot++)
            if (!g_pads[slot])
                break;
        if (slot == XBOX_MAX_CONTROLLERS)
            break;
        controller = SDL_GameControllerOpen(i);
        if (controller) {
            g_pads[slot] = controller;
            g_controller_connected[slot] = TRUE;
        }
    }
}

static SDL_GameController *controller_for_port_locked(DWORD port)
{
    SDL_GameController *controller = g_pads[port];

    if (!controller || !SDL_GameControllerGetAttached(controller)) {
        refresh_controllers_locked();
        controller = g_pads[port];
    }
    g_controller_connected[port] =
        controller && SDL_GameControllerGetAttached(controller);
    return g_controller_connected[port] ? controller : NULL;
}

/* Whether any controller is open: SDL must stay up for it at shutdown. */
int xbox_InputAnyOpen(void)
{
    int any = 0;

    update_controllers();
    SDL_LockJoysticks();
    for (int i = 0; i < XBOX_MAX_CONTROLLERS; i++) {
        if (g_pads[i] && !SDL_GameControllerGetAttached(g_pads[i])) {
            SDL_GameControllerClose(g_pads[i]);
            g_pads[i] = NULL;
            g_controller_connected[i] = FALSE;
        }
        any |= g_pads[i] != NULL;
    }
    SDL_UnlockJoysticks();
    return any;
}

void xbox_InputInit(void)
{
    /* Keep the default SIGINT/SIGTERM: SDL would turn them into an SDL_QUIT
     * that nothing reads without a window, and Ctrl-C would stop working. */
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    if (!SDL_WasInit(SDL_INIT_GAMECONTROLLER))
        SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER);
    SDL_LockJoysticks();
    refresh_controllers_locked();
    SDL_UnlockJoysticks();
}

DWORD xbox_InputGetState(DWORD dwPort, XBOX_INPUT_STATE *pState)
{
    if (dwPort >= XBOX_MAX_CONTROLLERS || !pState)
        return ERROR_DEVICE_NOT_CONNECTED;

    update_controllers();
    SDL_LockJoysticks();
    SDL_GameController *c = host_pads_off() ? NULL : controller_for_port_locked(dwPort);
    if (!c) {
        SDL_UnlockJoysticks();
        if (dwPort == 0 && kb_poll(pState))
            return ERROR_SUCCESS;

        return ERROR_DEVICE_NOT_CONNECTED;
    }

    memset(pState, 0, sizeof(XBOX_INPUT_STATE));
    pState->dwPacketNumber = ++g_packet[dwPort];

    {
        /* The host pad's inputs, then the bindings (as on Windows). */
        static const int sb[P_LT] = {
            SDL_CONTROLLER_BUTTON_DPAD_UP, SDL_CONTROLLER_BUTTON_DPAD_DOWN,
            SDL_CONTROLLER_BUTTON_DPAD_LEFT, SDL_CONTROLLER_BUTTON_DPAD_RIGHT,
            SDL_CONTROLLER_BUTTON_START, SDL_CONTROLLER_BUTTON_BACK,
            SDL_CONTROLLER_BUTTON_LEFTSTICK, SDL_CONTROLLER_BUTTON_RIGHTSTICK,
            SDL_CONTROLLER_BUTTON_A, SDL_CONTROLLER_BUTTON_B, SDL_CONTROLLER_BUTTON_X,
            SDL_CONTROLLER_BUTTON_Y, SDL_CONTROLLER_BUTTON_LEFTSHOULDER,
            SDL_CONTROLLER_BUTTON_RIGHTSHOULDER };
        int raw[P_COUNT] = {0}, i;
        for (i = 0; i < P_LT; i++)
            raw[i] = SDL_GameControllerGetButton(c, sb[i]) ? 32767 : 0;
        /* SDL trigger axes are 0..32767 */
        raw[P_LT] = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERLEFT);
        raw[P_RT] = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
        if (raw[P_LT] < 0) raw[P_LT] = 0;
        if (raw[P_RT] < 0) raw[P_RT] = 0;
        /* SDL Y axes point down; the Xbox's up -- invert (-1 - v: no overflow). */
        raw_stick(raw, P_LSL, P_LSR, SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTX));
        raw_stick(raw, P_LSD, P_LSU, -1 - SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTY));
        raw_stick(raw, P_RSL, P_RSR, SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTX));
        raw_stick(raw, P_RSD, P_RSU, -1 - SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTY));
        pad_apply(raw, pState);
    }
    SDL_UnlockJoysticks();

    if (dwPort == 0)
        keyboard_merge(pState);

    /* A port screen inspects the buttons here and may swallow them. */
    if (dwPort == 0 && xbox_ui_buttons &&
        !xbox_ui_buttons(&pState->Gamepad.wButtons, pState->Gamepad.bAnalogButtons)) {
        pState->Gamepad.wButtons = 0;
        memset(pState->Gamepad.bAnalogButtons, 0, sizeof pState->Gamepad.bAnalogButtons);
    }
    return ERROR_SUCCESS;
}

DWORD xbox_InputSetState(DWORD dwPort, const XBOX_VIBRATION *pVibration)
{
    if (dwPort >= XBOX_MAX_CONTROLLERS || !pVibration)
        return ERROR_DEVICE_NOT_CONNECTED;

    update_controllers();
    SDL_LockJoysticks();
    SDL_GameController *c = controller_for_port_locked(dwPort);
    if (!c) {
        SDL_UnlockJoysticks();
        return ERROR_DEVICE_NOT_CONNECTED;
    }

    /* SDL rumble needs a duration; refresh for ~1s on each call (the game
     * polls vibration continuously). */
    SDL_GameControllerRumble(c, pVibration->wLeftMotorSpeed,
                             pVibration->wRightMotorSpeed, 1000);
    SDL_UnlockJoysticks();
    return ERROR_SUCCESS;
}

BOOL xbox_InputIsConnected(DWORD dwPort)
{
    BOOL connected;

    if (dwPort >= XBOX_MAX_CONTROLLERS)
        return FALSE;
    update_controllers();
    SDL_LockJoysticks();
    connected = controller_for_port_locked(dwPort) != NULL;
    SDL_UnlockJoysticks();
    return connected;
}

DWORD xbox_InputGetCapabilities(DWORD dwPort, DWORD dwFlags, XBOX_INPUT_CAPABILITIES *pCaps)
{
    (void)dwFlags;
    if (dwPort >= XBOX_MAX_CONTROLLERS || !pCaps)
        return ERROR_DEVICE_NOT_CONNECTED;

    update_controllers();
    SDL_LockJoysticks();
    if (!controller_for_port_locked(dwPort)) {
        SDL_UnlockJoysticks();
        return ERROR_DEVICE_NOT_CONNECTED;
    }

    memset(pCaps, 0, sizeof(XBOX_INPUT_CAPABILITIES));
    pCaps->Type    = 1;   /* XINPUT_DEVTYPE_GAMEPAD */
    pCaps->SubType = 1;   /* XINPUT_DEVSUBTYPE_GAMEPAD */
    pCaps->Flags   = 0;
    SDL_UnlockJoysticks();
    return ERROR_SUCCESS;
}

#endif /* _WIN32 */

#undef xbox_InputGetState

#if defined(__ANDROID__)
/* RECOMP_PAD_TRACE: one line a second naming the ports the title polls. A
 * screen that draws but answers nothing looks exactly like a dead pad, and
 * a call counter is what tells the two apart. */
static void pad_trace(DWORD port, DWORD result)
{
    static int on = -1;
    static unsigned long calls, mask, found, last_sec;
    unsigned long now;

    if (on < 0)
        on = getenv("RECOMP_PAD_TRACE") != NULL;
    if (!on)
        return;
    calls++;
    mask |= 1ul << (port & 31);
    if (result == ERROR_SUCCESS)
        found++;
    now = (unsigned long)time(NULL);
    if (now == last_sec)
        return;
    if (last_sec)
        __android_log_print(ANDROID_LOG_INFO, "SSX3PAD", "%lu calls/s ok=%lu ports=0x%lx", calls, found, mask);
    calls = 0;
    found = 0;
    mask = 0;
    last_sec = now;
}
#endif

DWORD xbox_InputGetState(DWORD dwPort, XBOX_INPUT_STATE *pState)
{
    DWORD r = input_get_state_impl(dwPort, pState);
#if defined(__ANDROID__)
    pad_trace(dwPort, r);
    /* A port screen reads the host's button hook, which never sees the
     * phone's pad -- the pad writes the emulated device's report instead.
     * Merge the two here, where every poll passes, and let the screen
     * swallow the pad while it owns it. */
    if (dwPort == 0 && pState && xbox_ui_buttons) {
        unsigned short buttons = pState->Gamepad.wButtons;
        unsigned char analog[8];
        int i;

        memcpy(analog, pState->Gamepad.bAnalogButtons, sizeof analog);
        touch_pad_buttons(&buttons, analog);
        if (xbox_ui_buttons(&buttons, analog)) {
            pState->Gamepad.wButtons = buttons;
            for (i = 0; i < 8; i++)
                pState->Gamepad.bAnalogButtons[i] = analog[i];
        } else {
            memset(&pState->Gamepad, 0, sizeof pState->Gamepad);
        }
    }
#endif
    if (r == ERROR_SUCCESS && s_input_blocked && pState)
        memset(&pState->Gamepad, 0, sizeof pState->Gamepad);
    return r;
}
